# Copyright 2018-2024, Collabora, Ltd.
# Copyright 2024-2025, NVIDIA CORPORATION.
#
# SPDX-License-Identifier: BSL-1.0

set(tests
    tests_camera_profile
    tests_oxr_session_window_binding
    tests_cxx_wrappers
    tests_deque
    tests_generic_callbacks
    tests_history_buf
    tests_id_ringbuffer
    tests_json
    tests_openxr_layers
    tests_lowpass_float
    tests_lowpass_integer
    tests_pacing
    tests_quatexpmap
    tests_quat_change_of_basis
    tests_quat_swing_twist
    tests_rational
    tests_relation_chain
    tests_vector
    tests_worker
    tests_pose
    tests_view_rig_point
    tests_view_rig_follow
    tests_camera_rig_disparity
    tests_mirror_calib
    tests_mirror_marker
    tests_mirror_pose
    tests_vec3_angle
    tests_u_multi_display
    tests_dp_weave_scope
    tests_dp_windowless_d3d11
    tests_dp_windowless_d3d12
    tests_dp_windowless_vk
    tests_dp_windowless_gl
    tests_dp_vk_snap_window_rect
    tests_weave_snap_grid
    tests_weave_windows_scenario
    tests_lift_mailbox
    tests_sim_conversion
    tests_remote_conversion
    tests_conversion_abi
    tests_conv_wire
    tests_conv_select
    tests_conv_readiness
    tests_conv_registry
    tests_conv_store
    tests_conv_lift_camera
    tests_conv_lanes
    tests_conv_supervisor
    tests_conv_shm_ring
    tests_lift_abi
    tests_conv_viewsyn_math
    tests_aux_lift_viewpoint
    tests_aux_lift_rig_depth
    tests_aux_lift_reproject
    tests_lift_late_viewsyn_conformance
    tests_space_overseer_rig
    tests_rig_composer
    tests_aux_x11_scale
    tests_aux_display_desktop_select
    tests_cli_dims_check
    tests_cli_metres_check
    tests_cli_conv_run_math
    tests_cli_conv_warm_plan
    tests_cli_conv_models_pick
    tests_cli_conv_models_recommend
    tests_cli_lever_catalog
    tests_cli_input_predict
    tests_ipc_macos_keys
    tests_cli_dp_predict
    tests_cli_option_parse
    tests_component_setting_status
    tests_get_catalog
    tests_get_vendor_setup
    tests_comp_vblank_grid
    tests_comp_present_feedback
    tests_comp_late_weave_adapt
    tests_comp_copy_wait
    tests_comp_late_pick
    tests_comp_residual_window
    tests_comp_weave_present_feedback
    tests_comp_weave_pf_publish
    tests_comp_scanout_forecast
    tests_comp_weave_stage_stats
    tests_comp_feedback_pace
    tests_comp_late_weave_depth
    tests_comp_present_hook
    tests_comp_adopt_window_policy
    tests_comp_queue_drain
    tests_comp_grid_rate_cap
    tests_comp_grid_pace_mode
    tests_comp_zone_tier1
    tests_comp_swapchain_ring
    tests_aux_bg_neutrality
    tests_aux_color_encoding
    tests_aux_grip_surface
    tests_aux_cursor_depth
    tests_oxr_weave_chain
    tests_aux_stereo_comfort
    tests_aux_lift_cursor
    tests_aux_lift_autoconv
    tests_aux_stereo_auto
    tests_aux_rear_budget
    tests_aux_route_policy
    tests_aux_vk_queue_lock_route
    tests_aux_present_owner_route
    tests_aux_overlay_lease
    tests_aux_mini_window_tell
    tests_aux_zone_canvas
    tests_aux_tiling_zero_copy
    tests_aux_screen_info
    tests_u_screen_home
    tests_ipc_app_group
    tests_status_snapshot
    tests_status_ipc
    tests_client_failure_log
    tests_aux_display_edid_parse
    tests_aux_tiling_row_origin
    tests_aux_tiling_window_size
    tests_aux_atlas_mode_switch
    tests_aux_window_replug
    tests_aux_wayland_geom
    tests_comp_wl_move_sync_tag
    tests_comp_vk_async_handoff
    tests_aux_weave_span2d
    tests_aux_weave_present_origin
    tests_aux_display_live_rescale
    tests_aux_weave_flat
    tests_aux_weave_screen_mask
    tests_aux_wl_window_list
    tests_comp_multi_weave_eye_pick
    tests_aux_display_mode_hold
    tests_aux_window_visibility
    tests_aux_window_visibility_report
    tests_aux_weave_desktop
    tests_aux_mono_auto_2d
    tests_aux_tracking_any
    tests_comp_rear_budget
    tests_comp_segments
    tests_comp_metal_segments_geom
    tests_comp_texture_target
    tests_comp_texture_target_screens
    tests_comp_weave_screens
    tests_comp_lazy_transparency
    tests_comp_overlay_2d_vk
    tests_dp_vk_weave_sync
    tests_oxr_weave_latch
    tests_oxr_mcp_app_result
    tests_oxr_layer_space
    tests_oxr_view_config_rule
    tests_dxr_abi_snapshot
    tests_oxr_segment_views
    tests_segments_ipc
    tests_weave_segments
    tests_comp_workspace_screens
    tests_target_screen_pin
    tests_u_setting_per_screen
    tests_u_file_socket_path
    tests_u_sd_notify
    tests_u_eye_history
    tests_sim_eyes
    tests_dp_eye_positions_at
    tests_dp_snap_window_rect
    tests_dp_atlas_encoding_query
    tests_oxr_legacy_mode_rule
    tests_oxr_mode_fillable_rule
    tests_oxr_mode_observed_rule
    tests_comp_multi_mode_wish
    tests_oxr_tracking_properties_rule
    tests_oxr_hosted_raw_views_rule
    tests_oxr_input_providers_rule
    tests_xrt_active_mode_scale
    tests_u_rendering_modes
    tests_u_screen_modes
    tests_sim_display_modes
    tests_input_arbiter_rig
    tests_input_arbiter_rerank
    tests_input_arbiter_floor
    tests_input_arbiter_per_client
    tests_sim_input_nav
    tests_sim_input_hands
    tests_net_input_nav
    tests_sim_stylus_script
    tests_sim_stylus_mouse
    tests_gamepad_map
    tests_gamepad_hid_report
    tests_ultraleap_map
    tests_touch_gesture
    tests_comp_layer_view_camera
    tests_comp_color_policy
    tests_m_matrix_projection
    tests_stereo_camera
    tests_camera_consent
    tests_share_link
    tests_stereo_rectify
    tests_stereo_vrefine
    tests_stereo_uvc
    tests_sim_webcam_tracking
    tests_sim_tracking_webcam
    tests_sim_tracking_rig
	)
if(XRT_BUILD_DRIVER_QWERTY)
	list(APPEND tests tests_qwerty_camera_profile tests_qwerty_velocity)
endif()
# ADR-052 -- XR_DXR_spatial_workspace v25 over IPC: the screen list and the
# placement through their wire forms. Needs the generated protocol.
if(TARGET ipc_shared)
	list(APPEND tests tests_workspace_screens_ipc)
endif()
# browser#205 -- a bounded Windows IPC read gives up on a pipe peer that
# accepted and never answers (the client handshake's wedged-service case).
if(WIN32 AND TARGET ipc_shared)
	list(APPEND tests tests_ipc_pipe_read_timeout)
endif()
# #1727 -- the X11 qwerty front-end's edge logic (one click = one select edge).
if(XRT_BUILD_DRIVER_QWERTY AND XRT_HAVE_XCB AND NOT ANDROID)
	list(APPEND tests tests_qwerty_xcb)
endif()

# #1380 -- the input-provider host iface's display-geometry cache. Needs the
# loader itself (target_lists), so it is only registered where that target
# exists; everything it drives is the exact function pointer providers get.
if(TARGET target_lists)
	list(APPEND tests tests_input_host_geometry)
	# ADR-053 / #1999 -- the conversion-provider loader: manifest + registry row
	# parsing, ordering, the plug-in-kind router and the ABI gate.
	list(APPEND tests tests_conversion_loader)
	# ADR-054 N2 -- the shared component loader: the class-agnostic manifest /
	# registry row reader, ordering + shadowing, the load path and the ABI gate,
	# driven by test-only class rows.
	list(APPEND tests tests_component_loader)
	# ADR-054 N3c -- the one options contract's store: resolution order
	# (environment > user > machine / manifest), the DXR_<CLASS>_<ID>_<KEY>
	# mapping, the per-user JSON lookup, and a live POSIX round trip.
	list(APPEND tests tests_component_settings)
	# ADR-054 N5 / ADR-064 §5 -- the licence-state contract every class shares
	# (vocabulary, sanitising, the conversion mapping), the activation
	# hand-over, the `secret` setting type (redaction rule + a live POSIX round
	# trip) and the reference script the sim providers run.
	list(APPEND tests tests_component_license)
	# ADR-054 N7 (#2143) -- the EmulatedControllers gate: the root-policy
	# resolve rule (user over machine, under Policy\Lock) and the input
	# loader's live POSIX per-user file read with HOME redirected.
	list(APPEND tests tests_input_emulated_controllers)
	# ADR-034 Amendment 8 -- a single tool declared DOMINANT_HAND_CONTROLLER
	# resolves by the handedness policy (right by default), never ANY's left
	# first; the get_handedness host slot sits in the former reserved[8].
	list(APPEND tests tests_input_handedness)
	# ADR-034 Amendment 5 (#2181) -- per-client input selection policy: the
	# per-family precedence (Lock > per-app pin > request > PreferredPlugin),
	# the exe-basename per-app key, and the live POSIX per-app pin file.
	list(APPEND tests tests_input_selection_policy)
	# ADR-053 / #2006 -- conversion diagnostics: the snapshot's conversion rows
	# (DIAG reply size, generation, CONV_* warnings, `conv list --json`), and the
	# headless pass + selftest exit-13 path on stub providers.
	list(APPEND tests tests_conv_snapshot)
	# §5.6 (ADR-057 amendment 2026-11-27) -- locally built models: the store's
	# build sequence against a fake builder, the acceptance record, the
	# builder provenance rule; model_request never builds.
	list(APPEND tests tests_conv_model_build)
	# ADR-054 N6 Part 2 -- the viewer arbitration (DP > provider > nominal), the
	# composed XR_DXR_display_info advertisement, the viewer-policy slot rule,
	# the -tracking-provider.json router and sim_tracking's script (pure).
	list(APPEND tests tests_viewer_arbitration)
	# Tracking-provider-discovery §4a / ADR-054 N8 -- the viewer pose page
	# (seqlock, wrap, torn-read stress, stale), its named shm, the host supervisor.
	list(APPEND tests tests_viewer_pose_page)
	# The runtime-owned camera calibration store + the get_camera_pose answer both
	# host ifaces give (tracking-provider-discovery.md section 6).
	list(APPEND tests tests_camera_calib)
	# Multi-screen M1 -- target_screens_build: registry -> per-screen list.
	list(APPEND tests tests_target_screens)
	# ADR-047 Amendment 8 -- display hotplug: the claim sweep's scheduler, the
	# per-monitor winner across a hotplug, the published-list comparison.
	list(APPEND tests tests_target_display_hotplug)
endif()
# Multi-screen M0 (#69) -- where a plug-in without probe_displays gets its
# synthesized display claim (its panel's monitor, not the primary). Pure
# policy in the loader, so it needs target_lists like the test above.
if(TARGET target_lists)
	list(APPEND tests tests_target_backcompat_claim)
	# ADR-045 Amendment 2026-11-22 -- the platform remedy: the loader's
	# struct_size-gated query + sanitiser (old plug-in, NUL forcing, https-only
	# URL) and the one human line / JSON keys every surface prints.
	list(APPEND tests tests_plugin_platform_remedy)
endif()
# Display dashboard phase 8 -- workspace-controller launch settings: the hotkey
# grammar, service.json's `controllers` map, the active-controller selection
# rule and the `workspace list --json` document (target_workspace_config).
if(TARGET target_workspace_config)
	list(APPEND tests tests_service_workspace_config)
endif()
# #960 CONTROLLER-class verification on POSIX: realpath-compare of the peer's
# (kernel-resolved) executable against a manifest `binary` that may be a symlink.
if(TARGET target_workspace_config AND NOT WIN32)
	list(APPEND tests tests_service_client_class)
endif()
# MCP capability marker paths per platform (desktop Linux: XDG config, /etc).
list(APPEND tests tests_u_mcp_capability)
# #2207 -- the capture-trigger plumbing the service weave engine uses: the
# per-client tag trigger, the input/atlas/woven sibling names, RGBA8 readback.
list(APPEND tests tests_u_capture_intent_tag)
# Desktop-Linux workspace orchestrator (spawn / respawn / hotkey arming, with a
# stubbed hotkey backend and a shell-script controller) and the Linux hotkey
# worker built without its D-Bus / X11 backends -- neither touches the desktop.
if(TARGET target_workspace_config AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
	list(APPEND tests tests_service_orchestrator_linux tests_service_hotkey_linux)
endif()
# ADR-051 D6: the service's DRM hotplug feeder -- the kernel-uevent parser and
# the polling fallback's status hash, against recorded uevent payloads.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
	list(APPEND tests tests_service_drm_hotplug_linux)
endif()
if(XRT_HAVE_D3D11)
	list(APPEND tests tests_aux_d3d_d3d11 tests_aux_d3d_render_adapter tests_comp_client_d3d11
	     tests_comp_xbridge_plane_policy tests_comp_split_gate tests_comp_hub_follow tests_comp_eye_dp_policy
	     tests_comp_service_placement
	     tests_comp_failsafe_2d_policy tests_comp_eye_mode_policy tests_comp_app_snap_policy
	     tests_comp_override_wish_policy
	     tests_comp_wish_replay_policy
	     tests_comp_mode_lease_policy
	     tests_comp_mode_request_policy
	     tests_comp_weave_windows
	     tests_comp_weave_mask_log
	     tests_comp_panel_vote_policy
	     tests_comp_flat_repaint_policy
	     tests_comp_primary_lens_policy
	     tests_comp_client_present_policy
	     tests_comp_present_owner_policy
	     tests_comp_present_pace
	     tests_comp_horizon_terms
		)
endif()
if(XRT_HAVE_D3D12)
	list(APPEND tests tests_comp_client_d3d12)
	# #1503 -- the D3D12 swapchain image format policy (typed request ->
	# TYPELESS resource). Pure header functions plus one optional
	# device-backed creation check that self-skips without a D3D12 device.
	list(APPEND tests tests_comp_d3d12_swapchain_format)
endif()
if(WIN32 AND (XRT_HAVE_D3D11 OR XRT_HAVE_D3D12))
	# #918 D12-1 — the masked-composite HLSL that comp_d3d11_outcomp and
	# comp_d3d12_outcomp both compile. D3DCompile/D3DReflect need no device.
	list(APPEND tests tests_comp_masked_composite_shaders)
endif()
if(WIN32 AND XRT_HAVE_D3D11)
	# #1601 — the layered (Texture2DArray) layer-shader variants that carry
	# subImage.imageArrayIndex, in the in-process D3D11 renderer and in the
	# D3D11 service. Reflection only; D3DCompile/D3DReflect need no device.
	list(APPEND tests tests_comp_layer_array_shaders)
	# #1601 — the pixel oracle the reflection suite cannot be: does the slice
	# index actually reach the sampler. WARP, so no GPU; SKIPs if no D3D11
	# device exists at all.
	list(APPEND tests tests_comp_layer_array_warp)
	# #1602 — the equirect2 shader pair: does a screen ray land on the right
	# part of the sphere, and does a layer stay inside its angular extent.
	# WARP, same as above; SKIPs if no D3D11 device exists at all.
	list(APPEND tests tests_comp_layer_equirect2_warp)
	# The 2D plane's alpha probe (lazy present chain) against the masked
	# composite it predicts, pixels read back. WARP, same as above.
	list(APPEND tests tests_comp_outcomp_plane_probe_warp)
	# #1956 — the D3D11 service's swapchain format policy (VkFormat wire map,
	# typeless depth, bind flags, advertised depth set) plus a WARP check that a
	# depth image created the production way shares across devices (NT handle,
	# keyed mutex, D3D11 + D3D12 open). SKIPs if no WARP device exists.
	list(APPEND tests tests_comp_d3d11_service_formats)
	# #3129 — the lazy present chain's opaque chain in its child window, on the
	# real D3D11 target: WARP device, an app window that is never shown.
	list(APPEND tests tests_comp_d3d11_lazy_chain_child)
endif()
# #1956 — depth swapchains for GL clients over IPC (WGL_NV_DX_interop2 path):
# the GL depth recipe / format filter / transfer layout, cross-checked against
# the D3D11 service's format policy, plus a WARP run of the D3D11 half of the
# release copy (colour-family staging -> TYPELESS shared depth under the keyed
# mutex). SKIPs if no WARP device exists.
if(WIN32 AND XRT_HAVE_D3D11 AND XRT_HAVE_OPENGL AND TARGET aux_ogl)
	list(APPEND tests tests_comp_gl_d3d11_depth)
endif()
if(TARGET comp_d3d11_lift)
	# ADR-053 P1a (#2003) -- the legacy lift path's golden replay on WARP: the
	# sim_display fake behind d3d11_lift, its output bytes pinned before the
	# conversion core took over the lift thread. SKIPs without a D3D11 device.
	list(APPEND tests tests_lift_dp_golden)
	if(TARGET ipc_server_conv)
		# #2054 -- XR_DXR_lift spec-4 transports on WARP (D3D11 NT + region,
		# NT + D3D fence, a D3D12 resource + ID3D12Fence, CPU bytes, CPU
		# export), each reproducing tests_lift_dp_golden's pinned SBS bytes.
		list(APPEND tests tests_ipc_conv_v4_transports)
	endif()
endif()
if(TARGET comp_d3d11_conv_host_lane)
	# ADR-053 P2 (#2034) -- the satellite's D3D11 lane on WARP (debug layer when
	# installed): the host fence is observed on the CPU before any copy, and a
	# host that never signals costs a bounded CPU wait, never a GPU one.
	list(APPEND tests tests_conv_host_lane_d3d11)
endif()
if(WIN32)
	# ADR-053 P2 (#2035) -- roadmap §11.2: shared NT-handle textures + shared
	# fences across a process boundary on WARP, a queue wait on a fence whose
	# signaller died, and the wrong-adapter open (hardware: DXR_TEST_D3D11_HW=1).
	list(APPEND tests tests_conv_d3d11_xproc)
endif()
if(TARGET comp_d3d11_conv_viewsyn)
	# ADR-053 S5 -- the reference view synthesis on WARP: a synthetic step edge
	# rendered into 2 and 4 views, parallax checked against u_conv_viewsyn's
	# CPU march. SKIPs if no D3D11 device exists at all.
	list(APPEND tests tests_conv_viewsyn_d3d11)
endif()
if(TARGET comp_vk_conv_viewsyn)
	# ADR-053 P5 -- the Vulkan reference view synthesis against a CPU golden of
	# the same passes, plus the D3D11 test's step-edge oracles. SKIPs with no
	# Vulkan device.
	list(APPEND tests tests_conv_viewsyn_vk)
endif()
if(TARGET comp_vk_stereo_remap)
	# The Vulkan stereo rectification against the CPU path, byte for byte, and
	# its failure paths. SKIPs with no Vulkan device.
	list(APPEND tests tests_stereo_remap_vk)
endif()
if(TARGET comp_vk_conv)
	# ADR-053 P5 -- the Vulkan GPU glue: the allocation rule, exportable memory
	# (opaque fd / dma-buf on Linux, IOSurface export + import on macOS), CPU <->
	# image round trips, the mirror upload, S6 readback, S5 on CPU inputs, and a
	# composed conversion through the core. SKIPs with no Vulkan device.
	list(APPEND tests tests_conv_vk_gpu)
endif()
if(TARGET comp_d3d11_conv_content)
	# #2030 -- still-image dedupe of GPU PHOTO inputs on WARP: the content
	# check's key drives the core (two identical inputs -> one convert, a
	# changed block -> another). SKIPs without a D3D11 device.
	list(APPEND tests tests_conv_gpu_dedupe)
endif()
if(XRT_HAVE_VULKAN)
	list(APPEND tests tests_comp_client_vulkan tests_uv_to_tangent)
endif()
if(XRT_HAVE_VULKAN
   AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND NOT ANDROID
	)
	# #1699 R5 -- vk/vk_dmabuf.h: dma-buf export/import round trip, SYNC_FD
	# semaphores, fd hygiene, failure paths closing the fd. Headless; runs on
	# every Vulkan device present and SKIPs when none offers dma-buf + DRM
	# format modifiers (a CI runner's lavapipe has no DRM device).
	list(APPEND tests tests_vk_dmabuf)
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
	# Multi-screen M0 (#69) -- the desktop-Linux EDID enumeration: EDID
	# parser, DRM sysfs reader (against a temp-dir fixture) and the
	# RandR <-> DRM join. Hardware-free.
	list(APPEND tests tests_aux_display_edid_linux)
	# The no-X11-display placement fallback (ds1-linux 2026-11-30): Mutter
	# DisplayConfig state -> X11 placement space -> DRM join -> claim rule,
	# plus the session-environment report. Hardware- and desktop-free; the
	# D-Bus reply parse runs when libdbus-1-dev is present.
	list(APPEND tests tests_aux_display_mutter_fallback)
	# sim_display adopts a real monitor's device mode + EDID size on desktop
	# Linux (the #369 fix's twin): the pick, pinned on the DS1 box's records
	# and end to end from a temp-dir DRM sysfs fixture.
	list(APPEND tests tests_sim_display_monitor_geometry)
	# The process-wide Xlib lock (#2820 follow-up): exclusion, identity with
	# the desktop-rect resolver's lock, and an X stress when DISPLAY is set.
	list(APPEND tests tests_aux_xlib_lock)
endif()
if(APPLE)
	# macOS monitor enumeration -- CG vendor byte order, the EDID <-> display
	# match, the shared parser on an IOKit EDID, and a live smoke check that
	# SKIPs on a headless runner.
	list(APPEND tests tests_aux_display_edid_macos)
endif()
if(TARGET comp_vk_native
   AND CMAKE_SYSTEM_NAME STREQUAL "Linux"
   AND NOT ANDROID
	)
	# #1602 -- the vk_native equirect2 draw, rendered: the Vulkan twin of
	# tests_comp_layer_equirect2_warp. Prefers a CPU (lavapipe) device and
	# SKIPs when there is no Vulkan device at all.
	list(APPEND tests tests_comp_vk_equirect2_draw)
endif()
if(TARGET comp_vk_segs)
	# ADR-047 Amendment 8, home gone (#2305) -- the window-handle hand-back
	# before a screen-list rebuild, end to end through the Vulkan segment
	# manager with fake display processors (no Vulkan device needed).
	list(APPEND tests tests_comp_segments_home_gone)
endif()
if(XRT_FEATURE_OPENXR)
	list(APPEND tests tests_input_transform)
	# #3152 -- acquire / wait / release bookkeeping when a compositor call fails,
	# and the lost-device mapping, over a scripted xrt_swapchain (no GPU).
	list(APPEND tests tests_oxr_swapchain_failures)
endif()
# #2005 -- the XR_DXR_lift v3 startup sequence (properties -> stream ->
# submit -> first result, IPC session and ADR-049 lift-only link), pinned
# before ADR-053 re-points the handlers. Needs the generated IPC client header
# and the lift entry points (not built on Android).
if(XRT_FEATURE_OPENXR
   AND TARGET ipc_client
   AND NOT ANDROID
	)
	list(APPEND tests tests_oxr_lift_startup)
endif()
# ADR-067 -- XR_DXR_weave v27 window objects: lifetime, limits, validation, and
# the unchanged messages of a session without them, over a fake service.
if(XRT_FEATURE_OPENXR
   AND TARGET ipc_client
   AND NOT ANDROID
	)
	list(APPEND tests tests_oxr_weave_window)
endif()
# #2005 -- the v3 lift handlers routed to the conversion core (the adapter
# the handlers call, server/ipc_server_conv.c), driven with the CPU fake
# provider. Needs the ipc_server_conv target (built with the IPC subtree).
if(TARGET ipc_server_conv)
	list(APPEND tests tests_ipc_lift_core)
	# #2003 -- the legacy DP-lift adapter + the legacy golden replay through the
	# core and the v3 route, with a scripted lift-thread backend (no GPU).
	list(APPEND tests tests_conv_dp_lift)
	# #2054 -- XR_DXR_lift spec 4 at the conv_* adapter: the create rules, the
	# opt-in / ordered / deduplicated task events, ProvidersChanged on an
	# install, the depth-kind contract; and the four v3-observable shifts as
	# golden tests (spec XR_DXR_lift.md section 14.2).
	list(APPEND tests tests_ipc_conv_v4 tests_lift_v3_shifts)
	if(NOT WIN32)
		# The POSIX CPU I/O glue (spec-4 CPU kinds without a D3D11 device).
		list(APPEND tests tests_ipc_conv_cpu)
	endif()
endif()
if(XRT_FEATURE_OPENXR)
	# #1488 -- XR_EXT_view_configuration_views_change. Compiles
	# oxr_views_change.c straight into the unit and injects now_ns, so the
	# 1 Hz throttle is deterministic (no sleeping, no wall clock, no
	# compositor). Its integration half additionally dlopens the built
	# runtime when there is one, and SKIPs without a registered DP.
	list(APPEND tests tests_oxr_view_config_views_change)
endif()
if(XRT_FEATURE_OPENXR AND XRT_FEATURE_OPENXR_HEADLESS AND RUNTIME_TARGET)
	# #1370 -- drives the BUILT runtime library through the public OpenXR API
	# on a headless session (see the file header). Needs a registered display
	# processor at run time and SKIPs without one, so the unregistered ctest
	# pass stays green; CI re-runs it after registering sim-display.
	list(APPEND tests tests_oxr_view_space)
endif()
if(XRT_HAVE_OPENGL
   AND XRT_HAVE_OPENGL_GLX
   AND XRT_HAVE_SDL2
   AND (WIN32 OR VK_USE_PLATFORM_XLIB_XRANDR_EXT)
	)
	set(_have_opengl_test ON)
	list(APPEND tests tests_comp_client_opengl)
endif()
# ADR-053 D5 (#2033) -- the conversion-host satellite binary, spawned with the
# sim provider over a loopback channel; describe / warm / one submit through
# the shm rings, and the exit-code table. Headless (CPU lane).
if(TARGET displayxr-conversion-host
   AND TARGET drv_sim_conversion_plugin
   AND TARGET target_lists
	)
	list(APPEND tests tests_conv_host_satellite)
endif()

# ADR-053 P2 (#2032): the OS process layer of the conversion-host satellite
# (os_process.h) against a real helper child. Windows, desktop Linux, macOS.
if(WIN32 OR APPLE OR (CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID))
	list(APPEND tests tests_conv_os_process)
	# #2034: the satellite host proxy against a scripted host process.
	list(APPEND tests tests_conv_proxy)
endif()

# ADR-056 -- XR_DXR_desktop_control's common layer (consent state machine,
# store + audit, queue, safety layer) end to end over the in-memory fake
# backend. Desktop OSes only, like aux_desktop itself.
if(TARGET aux_desktop)
	list(APPEND tests tests_desktop_control)
endif()

# ADR-064 step 4: `displayxr-cli catalog`, the front end over dxr-get, driven
# against a fake engine. Wherever the CLI is built (every desktop OS).
if(TARGET cli_catalog)
	list(APPEND tests tests_cli_catalog)
endif()

# `displayxr-cli report`: redaction, the 5 MB budget and the zip writer.
if(TARGET cli_report)
	list(APPEND tests tests_cli_report)
endif()

foreach(testname ${tests})
	add_executable(${testname} ${testname}.cpp)
	target_link_libraries(${testname} PRIVATE xrt-external-catch2)
	target_link_libraries(${testname} PRIVATE aux_util)
	add_test(NAME ${testname} COMMAND ${testname} --success --allow-running-no-tests)
endforeach()

# The committed depth vectors are what every port of the depth and convergence
# rules is tested against (docs/guides/depth-and-convergence.md). This fails as
# soon as the reference code stops giving those answers: the moment to
# regenerate the file and tell the ports
# (displayxr-depth-check vectors > tests/vectors/depth_vectors.json).
if(TARGET displayxr-depth-check)
	add_test(
		NAME depth_check_vectors
		COMMAND displayxr-depth-check vectors --check
		        ${CMAKE_CURRENT_SOURCE_DIR}/vectors/depth_vectors.json
		)
endif()

# For tests that require more than just aux_util, link those other libs down here.

# ADR-061 arm 2: the compositor share tap's hook surface over util/u_share_link,
# compiled straight in (portable C) so the test does not need the compositor module.
target_sources(tests_share_link PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/xbridge/comp_xbridge_share_tap.c)
target_include_directories(tests_share_link PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/xbridge)

if(TARGET tests_aux_xlib_lock)
	target_link_libraries(tests_aux_xlib_lock PRIVATE ${CMAKE_DL_LIBS})
endif()

if(TARGET tests_aux_display_mutter_fallback AND XRT_HAVE_DBUS)
	# Builds GetCurrentState replies with the real libdbus; the code under
	# test dlopens the same libdbus-1.so.3.
	target_compile_definitions(tests_aux_display_mutter_fallback PRIVATE DXR_TEST_HAVE_DBUS)
	target_include_directories(tests_aux_display_mutter_fallback SYSTEM PRIVATE ${DBUS_INCLUDE_DIRS})
	target_link_libraries(tests_aux_display_mutter_fallback PRIVATE ${DBUS_LIBRARIES})
endif()

target_include_directories(tests_oxr_session_window_binding PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr)

if(TARGET tests_desktop_control)
	target_link_libraries(tests_desktop_control PRIVATE aux_desktop)
	# Spec version 3 (ADR-056 Amendment 3): held input, the shell target, the clipboard.
	target_sources(tests_desktop_control PRIVATE tests_desktop_control_v3.cpp)
endif()

# #1594 -- compiles oxr_layer_space.c straight into the unit and injects the
# relations oxr_space_locate_device() would have returned, so the VIEW/LOCAL
# coincidence is pinned with no session, no device and no GPU.
target_sources(
	tests_oxr_layer_space
	PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_layer_space.c
	)
target_include_directories(
	tests_oxr_layer_space
	PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
		${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
	)
target_link_libraries(tests_oxr_layer_space PRIVATE aux_math)

if(TARGET tests_desktop_control)
	# The backend hears when the CONTROL grant begins and ends (grant_changed): on
	# GNOME, window titles from the DisplayXR extension (v18) only while granted.
	target_sources(tests_desktop_control PRIVATE tests_desktop_control_titles.cpp)
endif()

if(TARGET tests_oxr_view_config_views_change)
	# PROJECT_SOURCE_DIR, not CMAKE_SOURCE_DIR -- the vendor plug-in's signing
	# recipe builds this runtime as a sub-project (see tests_rig_composer).
	target_sources(
		tests_oxr_view_config_views_change
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_views_change.c
		)
	target_include_directories(
		tests_oxr_view_config_views_change
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
			${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
			${PROJECT_SOURCE_DIR}/src/external/openxr_includes
		)
	target_link_libraries(tests_oxr_view_config_views_change PRIVATE aux_os xrt-interfaces)
	if(RUNTIME_TARGET)
		# Enables the integration half; without a runtime target the unit
		# half still builds and runs.
		target_compile_definitions(
			tests_oxr_view_config_views_change
			PRIVATE "DXR_RUNTIME_LIB_PATH=\"$<TARGET_FILE:${RUNTIME_TARGET}>\""
			)
		add_dependencies(tests_oxr_view_config_views_change ${RUNTIME_TARGET})
		if(NOT WIN32)
			target_link_libraries(tests_oxr_view_config_views_change PRIVATE ${CMAKE_DL_LIBS})
		endif()
	endif()
endif()

if(TARGET tests_qwerty_camera_profile)
	target_link_libraries(tests_qwerty_camera_profile PRIVATE drv_qwerty drv_qwerty_includes)
endif()

# The ABI pin for the published XR_DXR_* extensions shipped apps are built
# against (struct layouts, XrStructureType values, SPEC_VERSIONs). Generated by
# scripts/gen_dxr_abi_snapshot.py; it is all static_asserts, so a moved field
# fails the BUILD. Headers only.
target_link_libraries(tests_dxr_abi_snapshot PRIVATE xrt-external-openxr)

if(TARGET tests_qwerty_velocity)
	target_link_libraries(tests_qwerty_velocity PRIVATE drv_qwerty drv_qwerty_includes aux_math)
endif()

if(TARGET tests_qwerty_xcb)
	target_link_libraries(tests_qwerty_xcb PRIVATE drv_qwerty drv_qwerty_includes)
endif()

if(WIN32 AND XRT_HAVE_D3D11 AND XRT_FEATURE_OPENXR AND XRT_FEATURE_OPENXR_HEADLESS AND RUNTIME_TARGET)
	# Explicit acceptance probe: opens native windows, so never an automatic CTest.
	add_executable(tests_oxr_camera_profile EXCLUDE_FROM_ALL tests_oxr_camera_profile.cpp)
	target_include_directories(tests_oxr_camera_profile PRIVATE ${PROJECT_SOURCE_DIR}/src/external/openxr_includes)
	target_compile_definitions(tests_oxr_camera_profile PRIVATE "DXR_RUNTIME_LIB_PATH=\"$<TARGET_FILE:${RUNTIME_TARGET}>\"")
	target_link_libraries(tests_oxr_camera_profile PRIVATE d3d11 dxgi)
	add_dependencies(tests_oxr_camera_profile ${RUNTIME_TARGET})
endif()

# ADR-030/ADR-041 -- u_tiling_can_zero_copy(), the sole zero-copy gate. Header
# arithmetic only; it reads xrt_rendering_mode, hence xrt-interfaces.
target_link_libraries(tests_aux_tiling_zero_copy PRIVATE xrt-interfaces)

# Multi-screen M1 -- per-screen display-info derivation (u_screen_info.h):
# system-default / plug-in per-monitor slot / EDID-derived rules. Header only;
# it reads the plug-in ABI structs, hence xrt-interfaces.
target_link_libraries(tests_aux_screen_info PRIVATE xrt-interfaces)

# #2305 -- a live session's home screen across display hotplugs (u_screen_home):
# the SYSTEM_DEFAULT flag the segment managers read never leaves the session DP's panel.
target_link_libraries(tests_u_screen_home PRIVATE xrt-interfaces)

# Input focus follows the application (#962 follow-up): the pure sibling rule
# in ipc/shared/ipc_app_group.h — name, process tree, executable tie-break.
target_link_libraries(tests_ipc_app_group PRIVATE xrt-interfaces)
target_include_directories(tests_ipc_app_group PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/ipc)

# ADR-051 -- the display status snapshot: §4 warning rules, §3 JSON shape, §7
# text formatter (util/u_status_snapshot.h). Pure; synthetic snapshots only.
target_link_libraries(tests_status_snapshot PRIVATE xrt-interfaces)
# ADR-066 C1 -- the per-screen 3D-mode choice as `mode_3d` reports it
# (target_status_snapshot_fill_mode_3d_setting over the real per-user store).
if(TARGET target_lists)
	target_link_libraries(tests_status_snapshot PRIVATE target_lists aux_util)
	target_compile_definitions(tests_status_snapshot PRIVATE DXR_TEST_HAVE_TARGET_LISTS=1)
endif()

# ADR-051 D3 (phase 2) -- the snapshot crosses the DIAG IPC path as head + one
# screen row per system_get_status_snapshot reply + one client row per
# system_get_client_segments reply; this round-trips a synthetic snapshot
# through the generated message structs where the protocol is generated.
target_link_libraries(tests_status_ipc PRIVATE xrt-interfaces)
if(TARGET ipc_shared)
	target_link_libraries(tests_status_ipc PRIVATE ipc_shared)
	target_compile_definitions(tests_status_ipc PRIVATE DXR_TESTS_HAVE_IPC_PROTOCOL)
endif()

# Portable EDID parser (physical mm) shared by the Windows, Linux + macOS readers.
target_link_libraries(tests_aux_display_edid_parse PRIVATE aux_os xrt-interfaces)

# ADR-054 §4.1 / N6 Part 1 (#2144): the trunk's eye-pair ring sampled at a
# target time (exact / interpolate / bounded extrapolate / stale).
target_link_libraries(tests_u_eye_history PRIVATE aux_os xrt-interfaces)
# ... and the target-time slot on all five DP vtables: appended last, gated,
# falling back to the vendor horizon.
target_link_libraries(tests_dp_eye_positions_at PRIVATE xrt-interfaces)
# ... and the GL / D3D12 drag phase-snap slot (#2405): appended last, gated, no snap when absent.
target_link_libraries(tests_dp_snap_window_rect PRIVATE xrt-interfaces)
# ... and the D3D11 (#2273) + Vulkan (#2340) PQ atlas queries: appended last, gated, false when absent.
target_link_libraries(tests_dp_atlas_encoding_query PRIVATE xrt-interfaces)

if(TARGET tests_sim_display_monitor_geometry)
	# The pure pick is compiled straight in; the fixture path uses aux_os's
	# DRM sysfs reader + RandR <-> DRM join, as the plug-in does.
	target_sources(
		tests_sim_display_monitor_geometry
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display/sim_display_monitor_geometry.c
		)
	target_include_directories(
		tests_sim_display_monitor_geometry PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display
		)
	target_link_libraries(tests_sim_display_monitor_geometry PRIVATE aux_os xrt-interfaces)
endif()

# #1625 -- the atlas tile ROW ORIGIN: view 0 is the top-left tile as displayed,
# on every backend. The GL-vs-everyone-else disagreement was two lines of
# integer arithmetic, so it is pinned on the host rather than on five GPUs.
target_link_libraries(tests_aux_tiling_row_origin PRIVATE xrt-interfaces)

# A bound window with no size (minimized / not sized yet) must never become a
# 0x0 atlas at compositor create -- that failed xrCreateSession. The create-size
# pick and the window-scaled view are header arithmetic, pinned on the host.
target_link_libraries(tests_aux_tiling_window_size PRIVATE xrt-interfaces)

# The in-process D3D11 renderer atlas across a 2D <-> 3D switch: a legacy
# session's fixed-view-size atlas follows its tile grid; a mode-derived view
# size never takes the atlas past the worst-case cap. Header arithmetic,
# pinned on the host.
target_link_libraries(tests_aux_atlas_mode_switch PRIVATE xrt-interfaces)

target_link_libraries(tests_cxx_wrappers PRIVATE xrt-interfaces)
# part of #1633 -- u_grip_surface(), the one grip -> grip_surface transform.
# Pure geometry, so it needs the math library and nothing else.
target_link_libraries(tests_aux_grip_surface PRIVATE aux_math)

target_link_libraries(tests_history_buf PRIVATE aux_math)
target_link_libraries(tests_lowpass_float PRIVATE aux_math)
target_link_libraries(tests_lowpass_integer PRIVATE aux_math)
target_link_libraries(tests_quatexpmap PRIVATE aux_math)
target_link_libraries(tests_rational PRIVATE aux_math)
target_link_libraries(tests_relation_chain PRIVATE aux_math)
target_link_libraries(tests_pose PRIVATE aux_math)
# XR_DXR_view_rig spec 4 (#2189) -- the rig point mapping hand joints use IS the
# shared core's eye mapping: bit-for-bit against displayxr-common across a sweep,
# plus the issue's joint cases.
target_link_libraries(tests_view_rig_point PRIVATE aux_math)
# XR_DXR_view_rig spec 6 (ADR-034 Amendment 9): follow navigation's composition
# P' = P o S_k(L) -- identity when unset, translation scaled, rotation about the
# descriptor's own origin, locate-space independent.
target_link_libraries(tests_view_rig_follow PRIVATE aux_math)
# #2451: the legacy camera rig's disparity is canvas-relative, independent of the
# display's physical size and of the dormant display-rig virtual height.
target_link_libraries(tests_camera_rig_disparity PRIVATE aux_math)
# Mirror-alignment camera-pose calibration solver (tracking-provider-discovery.md, "Camera pose calibration").
target_link_libraries(tests_mirror_calib PRIVATE aux_math)
# The same calibration's marker set, detector and guided capture, on pictures rendered by the
# developer tool's own ray tracer (tools/tracking_rig/mirror_render.c, plain C).
target_sources(tests_mirror_marker PRIVATE ${PROJECT_SOURCE_DIR}/tools/tracking_rig/mirror_render.c)
target_include_directories(tests_mirror_marker PRIVATE ${PROJECT_SOURCE_DIR}/tools/tracking_rig)
target_link_libraries(tests_mirror_marker PRIVATE aux_math aux_util)
# Mirror pattern camera calibration (tracking-provider-discovery.md, "Mirror pattern calibration"):
# the solver (math/m_mirror_pose.h) and the observation file reader, on synthetic sets and on files
# from tools/tracking_rig/mirror_sim.py (tests/fixtures/gen_mirror_pose_fixtures.py writes them).
target_link_libraries(tests_mirror_pose PRIVATE aux_math aux_util)
target_compile_definitions(
	tests_mirror_pose PRIVATE "MIRROR_POSE_FIXTURE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/fixtures/mirror_pose\""
	)
target_link_libraries(tests_quat_change_of_basis PRIVATE aux_math)
target_link_libraries(tests_quat_swing_twist PRIVATE aux_math)
target_link_libraries(tests_vec3_angle PRIVATE aux_math)
target_link_libraries(tests_space_overseer_rig PRIVATE aux_math)

# #1580 -- the two infinite-far/reversed-depth projection builders. Pure
# aux_math; no device, no compositor.
target_link_libraries(tests_m_matrix_projection PRIVATE aux_math)

# #1580 -- the shared per-view camera resolver every backend's quad/cylinder/
# equirect/cube path consumes. Compiled straight into the unit (like
# tests_rig_composer) rather than linked from comp_util, which is Vulkan-gated
# and would drag a whole compositor into a test that needs no device at all.
# aux_math carries displayxr::math_xrt, i.e. dxr_view_math.h; the auxiliary dir
# is on the include path for math/m_api.h (the #1594 head -> root lift).
target_sources(
	tests_comp_layer_view_camera
	PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_layer_view_camera.c
	)
target_include_directories(
	tests_comp_layer_view_camera PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
					     ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
	)
target_link_libraries(tests_comp_layer_view_camera PRIVATE xrt-interfaces aux_math)
# #1581 -- the "no backend gates its draw on the return value" guard reads the
# backend sources as text (no device to render with), so it needs the compositor
# root as a path. PROJECT_SOURCE_DIR, not CMAKE_SOURCE_DIR: the vendor plug-in's
# signing recipe builds this runtime as a sub-project.
target_compile_definitions(
	tests_comp_layer_view_camera
	PRIVATE "DXR_COMP_SRC_DIR=\"${PROJECT_SOURCE_DIR}/src/xrt/compositor\""
	)

# #1589/#1610 -- the colour-policy guard reads the same backend sources as text
# (the encode is done by a hardware _SRGB render target, and there is no device
# here), so it needs the same compositor root. Registered unconditionally: it
# compiles no D3D header and links nothing, and a non-Windows CI run is exactly
# where a D3D backend quietly growing a local colour rule should still be
# caught. PROJECT_SOURCE_DIR, not CMAKE_SOURCE_DIR -- see above.
target_compile_definitions(
	tests_comp_color_policy PRIVATE "DXR_COMP_SRC_DIR=\"${PROJECT_SOURCE_DIR}/src/xrt/compositor\""
	)

if(TARGET tests_target_screens)
	target_link_libraries(tests_target_screens PRIVATE target_lists xrt-interfaces aux_os)
endif()
if(TARGET tests_viewer_arbitration)
	target_sources(
		tests_viewer_arbitration PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_tracking_script.c
		)
	target_include_directories(tests_viewer_arbitration PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking)
	target_link_libraries(tests_viewer_arbitration PRIVATE target_lists xrt-interfaces aux_util aux_os)
endif()
if(TARGET tests_viewer_pose_page)
	target_link_libraries(tests_viewer_pose_page PRIVATE target_lists xrt-interfaces aux_util aux_os)
endif()
if(TARGET tests_camera_calib)
	target_link_libraries(tests_camera_calib PRIVATE target_lists xrt-interfaces aux_util aux_os)
endif()
if(TARGET tests_target_display_hotplug)
	target_link_libraries(tests_target_display_hotplug PRIVATE target_lists xrt-interfaces aux_os)
endif()

if(TARGET tests_input_host_geometry)
	target_link_libraries(tests_input_host_geometry PRIVATE target_lists xrt-interfaces)
endif()
if(TARGET tests_conversion_loader)
	target_link_libraries(tests_conversion_loader PRIVATE target_lists xrt-interfaces aux_util)
	# Three stub binaries the loader is pointed at by path (never registered):
	# a well-formed provider, the same provider built against the next ABI
	# major, and a display-processor-shaped DLL with no conversion entry point.
	# ADR-054 N4 adds the display and input shapes and their ABI-mismatch
	# twins (`*_dp_abi`, `*_input_abi`): CI's per-class conformance step
	# registers those under HKLM for one self-test run to prove every class
	# loader rejects a foreign ABI major and falls through (ADR-020 rule 3).
	foreach(_stub ok abi dp dp_abi input input_abi tracking_abi)
		add_library(tests_conversion_loader_stub_${_stub} MODULE tests_conversion_loader_stub.c)
		target_link_libraries(tests_conversion_loader_stub_${_stub} PRIVATE xrt-interfaces)
		set_target_properties(tests_conversion_loader_stub_${_stub} PROPERTIES C_VISIBILITY_PRESET hidden PREFIX "")
		add_dependencies(tests_conversion_loader tests_conversion_loader_stub_${_stub})
	endforeach()
	target_compile_definitions(tests_conversion_loader_stub_ok PRIVATE STUB_KIND_CONVERSION)
	target_compile_definitions(
		tests_conversion_loader_stub_abi PRIVATE STUB_KIND_CONVERSION
							 "STUB_PLUGIN_API=(XRT_CONVERSION_PLUGIN_API_VERSION_CURRENT + 1)"
		)
	target_compile_definitions(tests_conversion_loader_stub_dp PRIVATE STUB_KIND_DISPLAY)
	target_compile_definitions(
		tests_conversion_loader_stub_dp_abi PRIVATE STUB_KIND_DISPLAY
							    "STUB_PLUGIN_API=(XRT_PLUGIN_API_VERSION_CURRENT + 1)"
		)
	target_compile_definitions(tests_conversion_loader_stub_input PRIVATE STUB_KIND_INPUT)
	target_compile_definitions(
		tests_conversion_loader_stub_input_abi PRIVATE STUB_KIND_INPUT
							       "STUB_PLUGIN_API=(XRT_INPUT_PLUGIN_API_VERSION_CURRENT + 1)"
		)
	# ADR-054 N6 Part 2: the viewer-tracking class's ABI-mismatch twin (N4 cell).
	target_compile_definitions(
		tests_conversion_loader_stub_tracking_abi PRIVATE STUB_KIND_TRACKING
								  "STUB_PLUGIN_API=(XRT_TRACKING_PLUGIN_API_VERSION_CURRENT + 1)"
		)
	target_compile_definitions(
		tests_conversion_loader
		PRIVATE "CONV_STUB_OK_PATH=\"$<TARGET_FILE:tests_conversion_loader_stub_ok>\""
			"CONV_STUB_ABI_PATH=\"$<TARGET_FILE:tests_conversion_loader_stub_abi>\""
			"CONV_STUB_DP_PATH=\"$<TARGET_FILE:tests_conversion_loader_stub_dp>\""
		)
endif()
if(TARGET tests_component_settings)
	target_link_libraries(tests_component_settings PRIVATE target_lists xrt-interfaces aux_util)
endif()
if(TARGET tests_component_license)
	target_link_libraries(tests_component_license PRIVATE target_lists xrt-interfaces aux_util xrt-external-cjson)
	# sim_common/sim_license.h: the header-only reference script.
	target_include_directories(tests_component_license PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers)
endif()
if(TARGET tests_input_emulated_controllers)
	target_link_libraries(tests_input_emulated_controllers PRIVATE target_lists xrt-interfaces aux_util)
endif()
if(TARGET tests_input_handedness)
	target_link_libraries(tests_input_handedness PRIVATE target_lists xrt-interfaces)
endif()
if(TARGET tests_input_selection_policy)
	target_link_libraries(tests_input_selection_policy PRIVATE target_lists xrt-interfaces aux_util)
endif()
if(TARGET tests_component_loader)
	target_link_libraries(tests_component_loader PRIVATE target_lists xrt-interfaces aux_util)
	# Reuses the conversion loader's stub binaries: a conversion-shaped module
	# and a display-processor-shaped one, so the shared load path can be shown
	# to resolve each class's entry point and refuse the other's.
	if(TARGET tests_conversion_loader_stub_ok)
		add_dependencies(tests_component_loader tests_conversion_loader_stub_ok tests_conversion_loader_stub_dp)
		target_compile_definitions(
			tests_component_loader
			PRIVATE "CONV_STUB_OK_PATH=\"$<TARGET_FILE:tests_conversion_loader_stub_ok>\""
				"CONV_STUB_DP_PATH=\"$<TARGET_FILE:tests_conversion_loader_stub_dp>\""
			)
	endif()
endif()
# #2436 -- a module whose static import cannot be resolved from the test
# process: the dependency is written to an isolated directory (never next to
# the dependent, the test executable, or on PATH), so loading the dependent
# fails with error 126 and the loader must name the missing import.
if(WIN32 AND TARGET tests_component_loader)
	add_library(tests_component_loader_dep SHARED tests_component_loader_missing_dep.c)
	target_compile_definitions(tests_component_loader_dep PRIVATE TCL_DEP_LIBRARY)
	set_target_properties(
		tests_component_loader_dep
		PROPERTIES PREFIX ""
			   OUTPUT_NAME "dxr_test_missing_dep"
			   RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tcl_isolated_dep"
			   ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/tcl_isolated_dep"
		)
	add_library(tests_component_loader_needs_dep MODULE tests_component_loader_missing_dep.c)
	target_link_libraries(tests_component_loader_needs_dep PRIVATE tests_component_loader_dep)
	set_target_properties(tests_component_loader_needs_dep PROPERTIES PREFIX "")
	add_dependencies(tests_component_loader tests_component_loader_needs_dep)
	target_compile_definitions(
		tests_component_loader
		PRIVATE "TCL_NEEDS_DEP_PATH=\"$<TARGET_FILE:tests_component_loader_needs_dep>\""
			"TCL_DEP_NAME=\"$<TARGET_FILE_NAME:tests_component_loader_dep>\""
		)
endif()
if(TARGET tests_conv_host_satellite)
	target_link_libraries(tests_conv_host_satellite PRIVATE conv_host_core xrt-interfaces aux_util)
	add_dependencies(tests_conv_host_satellite displayxr-conversion-host drv_sim_conversion_plugin
	                 tests_conversion_loader_stub_abi)
	target_compile_definitions(
		tests_conv_host_satellite
		PRIVATE "CONV_HOST_EXE=\"$<TARGET_FILE:displayxr-conversion-host>\""
			"SIM_CONVERSION_PATH=\"$<TARGET_FILE:drv_sim_conversion_plugin>\""
			"CONV_STUB_ABI_PATH=\"$<TARGET_FILE:tests_conversion_loader_stub_abi>\""
		)
	set_target_properties(tests_conv_host_satellite PROPERTIES CXX_STANDARD 17)
	if(WIN32)
		# The D3D11 NT-handle lane case (WARP, debug layer when installed).
		target_link_libraries(tests_conv_host_satellite PRIVATE d3d11 dxgi)
	endif()
endif()
if(TARGET tests_conv_snapshot)
	target_link_libraries(
		tests_conv_snapshot PRIVATE target_lists displayxr::conversion_core xrt-interfaces aux_util
					    xrt-external-cjson
		)
	# ADR-053 P4 (#2108): the model-store pack rows (std::filesystem temp store).
	target_link_libraries(tests_conv_snapshot PRIVATE displayxr::conversion_store)
	set_target_properties(tests_conv_snapshot PROPERTIES CXX_STANDARD 17)
	# The selftest verdict (cli_query_apply_conversion, exit 13) where the CLI's
	# query core is built.
	if(TARGET cli_query)
		# cli_query.c references xrt_instance_create: link the no-compositor instance too.
		target_link_libraries(tests_conv_snapshot PRIVATE cli_query target_instance_no_comp)
		target_compile_definitions(tests_conv_snapshot PRIVATE TESTS_HAVE_CLI_QUERY)
	endif()
	# Three stub providers handed to the headless pass by path (never registered).
	foreach(_stub good malformed bad_state)
		add_library(tests_conv_snapshot_stub_${_stub} MODULE tests_conv_snapshot_stub.c)
		target_link_libraries(tests_conv_snapshot_stub_${_stub} PRIVATE xrt-interfaces)
		set_target_properties(tests_conv_snapshot_stub_${_stub} PROPERTIES C_VISIBILITY_PRESET hidden PREFIX "")
		add_dependencies(tests_conv_snapshot tests_conv_snapshot_stub_${_stub})
	endforeach()
	target_compile_definitions(tests_conv_snapshot_stub_good PRIVATE STUB_VARIANT_GOOD)
	target_compile_definitions(tests_conv_snapshot_stub_malformed PRIVATE STUB_VARIANT_MALFORMED)
	target_compile_definitions(tests_conv_snapshot_stub_bad_state PRIVATE STUB_VARIANT_BAD_STATE)
	# The shipped sim provider through the same pass: what CI's selftest gate sees
	# (#2002). Linked in: its DLL needs the runtime DLLs next to it.
	if(TARGET sim_conversion_static)
		target_link_libraries(tests_conv_snapshot PRIVATE sim_conversion_static)
		target_compile_definitions(tests_conv_snapshot PRIVATE CONV_SNAP_SIM_STATIC)
	endif()
	target_compile_definitions(
		tests_conv_snapshot
		PRIVATE "CONV_SNAP_STUB_GOOD=\"$<TARGET_FILE:tests_conv_snapshot_stub_good>\""
			"CONV_SNAP_STUB_MALFORMED=\"$<TARGET_FILE:tests_conv_snapshot_stub_malformed>\""
			"CONV_SNAP_STUB_BAD_STATE=\"$<TARGET_FILE:tests_conv_snapshot_stub_bad_state>\""
		)
endif()
if(TARGET tests_target_backcompat_claim)
	target_link_libraries(tests_target_backcompat_claim PRIVATE target_lists xrt-interfaces aux_os)
endif()
if(TARGET tests_plugin_platform_remedy)
	target_link_libraries(tests_plugin_platform_remedy PRIVATE target_lists xrt-interfaces aux_os)
endif()

# #1380 rig composer -- the head device's pose source. Compiled straight into
# the unit (like tests_comp_rear_budget) rather than linked from target_lists,
# which would drag the whole prober/plug-in/builder stack into a test that needs
# no plug-in, no display and no provider. The one driver symbol it calls,
# qwerty_set_hmd_pose, is stubbed in the test file: that stub IS the fake qwerty.
# PROJECT_SOURCE_DIR, not CMAKE_SOURCE_DIR -- the vendor plug-in's signing recipe
# builds this runtime as a sub-project and a target_sources() path resolved
# against the wrong root is a hard configure error.
target_sources(
	tests_rig_composer PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common/target_rig_composer.c
	)
target_include_directories(
	tests_rig_composer PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common
			   ${PROJECT_SOURCE_DIR}/src/xrt/drivers
	)
target_link_libraries(tests_rig_composer PRIVATE xrt-interfaces aux_math aux_os)

# XR_DXR_cursor_depth v10: the weave submit's dma-buf descriptor lookups
# (oxr_weave_chain.h, header-only: the st_oxr include path and nothing else).
target_include_directories(
	tests_oxr_weave_chain PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
				      ${PROJECT_SOURCE_DIR}/src/external/openxr_includes
	)

if(TARGET tests_oxr_view_space)
	target_include_directories(
		tests_oxr_view_space PRIVATE ${PROJECT_SOURCE_DIR}/src/external/openxr_includes
		)
	target_compile_definitions(
		tests_oxr_view_space PRIVATE "DXR_RUNTIME_LIB_PATH=\"$<TARGET_FILE:${RUNTIME_TARGET}>\""
		)
	add_dependencies(tests_oxr_view_space ${RUNTIME_TARGET})
	if(NOT WIN32)
		target_link_libraries(tests_oxr_view_space PRIVATE ${CMAKE_DL_LIBS})
	endif()

	# #1631 — whether this build HAS a tracked role device to find. The
	# sim-display builder always adds the qwerty controllers, and those are the
	# only role devices a hardware-free headless session gets; without that
	# driver the system genuinely does not track and XR_FALSE is correct, so the
	# arm must know which build it is in rather than guess from the answer.
	target_compile_definitions(
		tests_oxr_view_space PRIVATE "DXR_TEST_HAVE_QWERTY=$<BOOL:${XRT_BUILD_DRIVER_QWERTY}>"
		)

	# #1486 -- the DXR_VIEW_CONFIG_LEGACY kill switch, in a SECOND ctest running
	# the SAME binary. It has to be its own process: the runtime reads the
	# variable through DEBUG_GET_ONCE_BOOL_OPTION, which caches the first read
	# for the life of the process, so one process cannot host both the new and
	# the legacy view-configuration mapping. The tag filter keeps this run to the
	# legacy case, and the case itself returns early (a SUCCEED, deliberately
	# not a Catch2 SKIP - build-windows.yml reads any "SKIPPED:" from this
	# binary as "the headless runtime did not come up") unless the variable is
	# set, so the plain registration above, which runs every case, pins nothing
	# there.
	add_test(NAME tests_oxr_view_space_legacy
		 COMMAND tests_oxr_view_space "[view_config_legacy]" --success --allow-running-no-tests
		)
	set_tests_properties(
		tests_oxr_view_space_legacy PROPERTIES ENVIRONMENT "DXR_VIEW_CONFIG_LEGACY=1"
		)

	# #1499 -- the mode floor, in two MORE processes of the same binary, for the
	# same reason as the legacy run above: sim-display's 3D kind (OUTPUT), its
	# start-up mode (START_3D) and its pin (FORCE_MODE) are read once, when the
	# plug-in creates its device, so one process cannot host both the floored
	# and the pinned case. ADR-065: the device serves {2D, the OUTPUT kind} and
	# starts in 2D, so the floored arm needs the quad kind AND START_3D=1, and
	# the pinned arm pins mode 1 (the quad kind). DXR_PLUGIN_EXCLUSIVE makes a
	# box that also has a vendor plug-in registered run these against
	# sim-display (CI registers sim-display alone, under that id). Both arms
	# SUCCEED with a WARN (never a Catch2 SKIP -- build-windows.yml reads any
	# "SKIPPED:" from this binary as "the headless runtime did not come up")
	# when their variables are absent, so the plain registration above pins
	# nothing here and stays green on a box with no >2-view mode.
	add_test(NAME tests_oxr_view_space_mode_floor
		 COMMAND tests_oxr_view_space "[mode_floor]" --success --allow-running-no-tests
		)
	set_tests_properties(
		tests_oxr_view_space_mode_floor
		PROPERTIES ENVIRONMENT "SIM_DISPLAY_OUTPUT=quad;SIM_DISPLAY_START_3D=1;DXR_PLUGIN_EXCLUSIVE=sim-display;DXR_TEST_ARM=mode_floor"
		)
	add_test(NAME tests_oxr_view_space_mode_pinned
		 COMMAND tests_oxr_view_space "[mode_pinned]" --success --allow-running-no-tests
		)
	set_tests_properties(
		tests_oxr_view_space_mode_pinned
		PROPERTIES ENVIRONMENT "SIM_DISPLAY_OUTPUT=quad;SIM_DISPLAY_FORCE_MODE=1;DXR_PLUGIN_EXCLUSIVE=sim-display;DXR_TEST_ARM=mode_pinned"
		)

	# #1499 kill switch, in a process of its OWN for the third time: the runtime
	# reads DXR_MODE_FLOOR through DEBUG_GET_ONCE_BOOL_OPTION, so a process that
	# has already answered "on" cannot also answer "off". This is what makes the
	# switch mean something -- the other arms only prove that the TEST reads the
	# variable, not that the runtime does.
	# #1631 — the CTS's own input configuration, in a process of its OWN for the
	# same one-shot reason as the arms above: DXR_INPUT_PROVIDERS is read through
	# CRT getenv at the FIRST instance create and the provider scan is latched
	# (`g_input_load_attempted`), so one process cannot host both "a provider is
	# loaded" and "none is". scripts/run_cts.ps1 always sets it to 0 so the hands
	# stay on qwerty, and that is precisely the configuration in which the
	# dynamic-role CACHE (empty until xrSyncActions) used to make
	# xrGetSystemProperties answer XR_FALSE.
	# #2189 — rig-scoped hand joints need a hand-tracking provider resident: the
	# sim-input plug-in through a generated manifest, in its own process (the
	# provider scan is one-shot per process).
	if(TARGET drv_sim_input_plugin)
		# Per-config directory: the manifest names the plug-in binary through
		# $<TARGET_FILE>, which differs per configuration on a multi-config
		# generator (Visual Studio), and file(GENERATE) must not write one path
		# with two contents. The environment rides in the COMMAND (cmake -E env),
		# where generator expressions are evaluated per configuration too.
		set(_rig_hands_dir "${CMAKE_CURRENT_BINARY_DIR}/rig_hands_plugins/$<CONFIG>")
		file(GENERATE
		     OUTPUT "${_rig_hands_dir}/200-sim-input-input-provider.json"
		     CONTENT "{\n  \"file_format_version\": \"1.0\",\n  \"plugin\": {\n    \"id\": \"sim-input\",\n    \"display_name\": \"DXR Sim Input\",\n    \"binary_path\": \"$<TARGET_FILE:drv_sim_input_plugin>\",\n    \"probe_order\": 200\n  }\n}\n"
		     )
		add_dependencies(tests_oxr_view_space drv_sim_input_plugin)
		# POSIX discovery reads XRT_PLUGIN_SEARCH_PATH; Windows discovery is
		# registry-only, so there the arm finds no provider and SUCCEEDs with a WARN.
		add_test(NAME tests_oxr_view_space_rig_hands
		         COMMAND ${CMAKE_COMMAND} -E env "XRT_PLUGIN_SEARCH_PATH=${_rig_hands_dir}"
		                 DXR_INPUT_SIM_INPUT_ENABLE=1 $<TARGET_FILE:tests_oxr_view_space> "[rig_hands]" --success
		                 --allow-running-no-tests
		         )
		# #2191 — HANDS=right PINCH=hold: one tracked hand holding one pinch.
		add_test(NAME tests_oxr_view_space_rig_hands_hold
		         COMMAND ${CMAKE_COMMAND} -E env "XRT_PLUGIN_SEARCH_PATH=${_rig_hands_dir}"
		                 DXR_INPUT_SIM_INPUT_ENABLE=1 DXR_INPUT_SIM_INPUT_HANDS=right
		                 DXR_INPUT_SIM_INPUT_PINCH=hold $<TARGET_FILE:tests_oxr_view_space> "[rig_hands_hold]"
		                 --success --allow-running-no-tests
		         )
	endif()
	# ADR-034 Amendment 8 -- a RIG_LOCAL_PHYSICAL pen ON the glass is at zero
	# parallax in the session's own views (LOCAL and STAGE, no rig, a display
	# rig, a camera rig): the sim-stylus plug-in through a generated manifest,
	# in its own process for the same one-shot provider scan. Windows discovery
	# is registry-only, so there the arm finds no pen and SUCCEEDs with a WARN.
	if(TARGET drv_sim_stylus_plugin)
		set(_stylus_dir "${CMAKE_CURRENT_BINARY_DIR}/stylus_plugins/$<CONFIG>")
		file(GENERATE
		     OUTPUT "${_stylus_dir}/190-sim-stylus-input-provider.json"
		     CONTENT "{\n  \"file_format_version\": \"1.0\",\n  \"plugin\": {\n    \"id\": \"sim-stylus\",\n    \"display_name\": \"DXR Sim Stylus\",\n    \"binary_path\": \"$<TARGET_FILE:drv_sim_stylus_plugin>\",\n    \"probe_order\": 190\n  }\n}\n"
		     )
		add_dependencies(tests_oxr_view_space drv_sim_stylus_plugin)
		add_test(NAME tests_oxr_view_space_stylus
		         COMMAND ${CMAKE_COMMAND} -E env "XRT_PLUGIN_SEARCH_PATH=${_stylus_dir}"
		                 DXR_INPUT_SIM_STYLUS_ENABLE=1 $<TARGET_FILE:tests_oxr_view_space> "[stylus_glass]"
		                 --success --allow-running-no-tests
		         )
	endif()
	# ADR-054 N6 Part 2 — the viewer-tracking class end to end: sim_tracking's
	# scripted sweep drives xrLocateViews through sim_display (EXTERNAL_OK, no
	# tracker of its own), and XR_DXR_display_info advertises the COMPOSED
	# MANAGED|MANUAL. Its own process (the tracking scan is one-shot), with the
	# sim-display manifest beside it so the dev build's DP is the one found.
	# POSIX only: discovery there reads XRT_PLUGIN_SEARCH_PATH, while Windows
	# discovery is registry-only, so the arms would find no provider and fail
	# (CI's per-class conformance step covers the Windows registry path).
	# XRT_PREFERRED_TRACKING_PLUGIN_ID pins sim-tracking and DXR_PLUGIN_EXCLUSIVE
	# pins sim-display: the search path ADDS a directory, it does not hide the
	# system one, so a provider or display plug-in installed on the box would
	# otherwise outrank them. (The hermetic block at the end of this file also
	# sets DXR_PLUGIN_SEARCH_PATH_ONLY, which hides the installed roots
	# outright; the pins keep these arms honest if run by hand without it.)
	if(NOT WIN32 AND TARGET drv_sim_tracking_plugin AND TARGET drv_sim_display_plugin)
		set(_viewer_dir "${CMAKE_CURRENT_BINARY_DIR}/viewer_tracking_plugins/$<CONFIG>")
		file(GENERATE
		     OUTPUT "${_viewer_dir}/200-sim-tracking-tracking-provider.json"
		     CONTENT "{\n  \"file_format_version\": \"1.0\",\n  \"plugin\": {\n    \"id\": \"sim-tracking\",\n    \"display_name\": \"DXR Sim Tracking\",\n    \"binary_path\": \"$<TARGET_FILE:drv_sim_tracking_plugin>\",\n    \"probe_order\": 200\n  }\n}\n"
		     )
		file(GENERATE
		     OUTPUT "${_viewer_dir}/200-sim-display.json"
		     CONTENT "{\n  \"file_format_version\": \"1.0\",\n  \"plugin\": {\n    \"id\": \"sim-display\",\n    \"display_name\": \"DXR Sim Display\",\n    \"binary_path\": \"$<TARGET_FILE:drv_sim_display_plugin>\",\n    \"probe_order\": 200\n  }\n}\n"
		     )
		add_dependencies(tests_oxr_view_space drv_sim_tracking_plugin drv_sim_display_plugin)
		add_test(NAME tests_oxr_view_space_viewer_tracking
		         COMMAND ${CMAKE_COMMAND} -E env "XRT_PLUGIN_SEARCH_PATH=${_viewer_dir}" DXR_ALLOW_DEV_PLUGIN_PATHS=1 XRT_PREFERRED_TRACKING_PLUGIN_ID=sim-tracking
		                 DXR_PLUGIN_EXCLUSIVE=sim-display DXR_TRACKING_SIM_TRACKING_ENABLE=1 DXR_TRACKING_SIM_TRACKING_PERIOD_MS=2000
		                 DXR_TRACKING_SIM_TRACKING_AMPLITUDE_M=0.1 DXR_VIEWER_POSE_PAGE=none
		                 $<TARGET_FILE:tests_oxr_view_space> "[viewer_tracking]" --success --allow-running-no-tests
		         )
		# (DXR_VIEWER_POSE_PAGE=none: never attach to a live service's page on a
		# dev box; this arm is the in-process LOCAL hosting.)

		# §4a out-of-process hosting end to end: probe, serve on demand, kill ->
		# restart with backoff, orderly stop, all read off the page here; and the
		# in-process runtime glue as a READER of that page (no provider loaded).
		if(TARGET displayxr-tracking-host)
			add_executable(tests_tracking_host tests_tracking_host.cpp)
			target_link_libraries(
				tests_tracking_host PRIVATE xrt-external-catch2 target_lists xrt-interfaces aux_util aux_os
				)
			target_compile_definitions(
				tests_tracking_host PRIVATE "TRACKING_HOST_EXE=\"$<TARGET_FILE:displayxr-tracking-host>\""
				)
			add_dependencies(tests_tracking_host displayxr-tracking-host drv_sim_tracking_plugin)
			add_test(NAME tests_tracking_host
			         COMMAND ${CMAKE_COMMAND} -E env "XRT_PLUGIN_SEARCH_PATH=${_viewer_dir}" DXR_ALLOW_DEV_PLUGIN_PATHS=1 XRT_PREFERRED_TRACKING_PLUGIN_ID=sim-tracking
			                 DXR_PLUGIN_EXCLUSIVE=sim-display DXR_TRACKING_SIM_TRACKING_ENABLE=1 DXR_TRACKING_SIM_TRACKING_SCRIPT=sweep
			                 DXR_TRACKING_SIM_TRACKING_PERIOD_MS=500 DXR_TRACKING_SIM_TRACKING_AMPLITUDE_M=0.1
			                 $<TARGET_FILE:tests_tracking_host> --success
			         )
		endif()

		# ADR-066 Part B, headless: the per-screen viewer-tracking setting (off / 3d /
		# always) over the real sim_tracking plug-in and the runtime glue. Two
		# processes (the scan is one-shot): the scripted source with its own opt-in
		# off (it serves only screens that ask), and SOURCE=webcam on the default
		# build's stub estimator ("unavailable: no face estimator"). No camera is
		# opened in either arm; DXR_VIEWER_POSE_PAGE=none keeps a dev box's
		# service page out of it.
		add_executable(tests_viewer_tracking_per_screen tests_viewer_tracking_per_screen.cpp)
		target_link_libraries(
			tests_viewer_tracking_per_screen PRIVATE xrt-external-catch2 target_lists xrt-interfaces aux_util
			                                         aux_os
			)
		add_dependencies(tests_viewer_tracking_per_screen drv_sim_tracking_plugin)
		add_test(NAME tests_viewer_tracking_per_screen_script
		         COMMAND ${CMAKE_COMMAND} -E env "XRT_PLUGIN_SEARCH_PATH=${_viewer_dir}" DXR_ALLOW_DEV_PLUGIN_PATHS=1 XRT_PREFERRED_TRACKING_PLUGIN_ID=sim-tracking
		                 DXR_TRACKING_SIM_TRACKING_SOURCE=script DXR_TRACKING_SIM_TRACKING_ENABLE=0
		                 DXR_VIEWER_POSE_PAGE=none
		                 $<TARGET_FILE:tests_viewer_tracking_per_screen> "[script],[script_default]" --success
		         )
		# The viewer prediction and its kill switch (DXR_VIEWER_PREDICT_FIT, read
		# once per process, so one arm each).
		add_test(NAME tests_viewer_tracking_per_screen_predict_fit
		         COMMAND ${CMAKE_COMMAND} -E env "XRT_PLUGIN_SEARCH_PATH=${_viewer_dir}" DXR_ALLOW_DEV_PLUGIN_PATHS=1 XRT_PREFERRED_TRACKING_PLUGIN_ID=sim-tracking
		                 DXR_TRACKING_SIM_TRACKING_SOURCE=script DXR_TRACKING_SIM_TRACKING_ENABLE=0
		                 DXR_VIEWER_POSE_PAGE=none DXR_VIEWER_PREDICT_FIT=1
		                 $<TARGET_FILE:tests_viewer_tracking_per_screen> "[predict_fit]" --success
		         )
		add_test(NAME tests_viewer_tracking_per_screen_predict_two
		         COMMAND ${CMAKE_COMMAND} -E env "XRT_PLUGIN_SEARCH_PATH=${_viewer_dir}" DXR_ALLOW_DEV_PLUGIN_PATHS=1 XRT_PREFERRED_TRACKING_PLUGIN_ID=sim-tracking
		                 DXR_TRACKING_SIM_TRACKING_SOURCE=script DXR_TRACKING_SIM_TRACKING_ENABLE=0
		                 DXR_VIEWER_POSE_PAGE=none DXR_VIEWER_PREDICT_FIT=0
		                 $<TARGET_FILE:tests_viewer_tracking_per_screen> "[predict_two]" --success
		         )
		add_test(NAME tests_viewer_tracking_per_screen_stub
		         COMMAND ${CMAKE_COMMAND} -E env "XRT_PLUGIN_SEARCH_PATH=${_viewer_dir}" DXR_ALLOW_DEV_PLUGIN_PATHS=1 XRT_PREFERRED_TRACKING_PLUGIN_ID=sim-tracking
		                 DXR_TRACKING_SIM_TRACKING_SOURCE=webcam DXR_TRACKING_SIM_TRACKING_ENABLE=0
		                 DXR_TRACKING_SIM_TRACKING_WEBCAM_ESTIMATOR=none DXR_VIEWER_POSE_PAGE=none
		                 $<TARGET_FILE:tests_viewer_tracking_per_screen> "[stub]" --success
		         )

		# Camera-pose calibration end to end (tracking-provider-discovery.md, "Camera
		# pose calibration"): the real sim_tracking plug-in with a hidden
		# CAMERA_TRUE_POSE -> camera-space samples at five dots x two distances ->
		# the solver -> CAMERA_POSE_0 -> the provider's display-space output. The
		# collected pairs feed the CLI arms (`tracking calibrate solve` on them,
		# `tracking calibrate --watch --json` on the live provider).
		add_executable(tests_tracking_calibrate_e2e tests_tracking_calibrate_e2e.cpp)
		target_link_libraries(
			tests_tracking_calibrate_e2e PRIVATE xrt-external-catch2 target_lists xrt-interfaces aux_math aux_util
			                                     aux_os
			)
		add_dependencies(tests_tracking_calibrate_e2e drv_sim_tracking_plugin)
		set(_calib_pairs "${CMAKE_CURRENT_BINARY_DIR}/tracking_calibrate_e2e_pairs.json")
		# With the CLI built, the commit goes through the real 'tracking calibrate apply'.
		set(_calib_cli "")
		if(TARGET cli)
			add_dependencies(tests_tracking_calibrate_e2e cli)
			set(_calib_cli "DXR_CALIB_E2E_CLI=$<TARGET_FILE:cli>")
		endif()
		add_test(NAME tests_tracking_calibrate_e2e
		         COMMAND ${CMAKE_COMMAND} -E env "XRT_PLUGIN_SEARCH_PATH=${_viewer_dir}" DXR_ALLOW_DEV_PLUGIN_PATHS=1 XRT_PREFERRED_TRACKING_PLUGIN_ID=sim-tracking
		                 "DXR_CALIB_E2E_OUT=${_calib_pairs}" ${_calib_cli} $<TARGET_FILE:tests_tracking_calibrate_e2e>
		                 --success
		         )
		set_tests_properties(tests_tracking_calibrate_e2e PROPERTIES FIXTURES_SETUP calib_pairs)
		if(TARGET cli)
			add_test(NAME tracking_calibrate_cli_solve
			         COMMAND $<TARGET_FILE:cli> tracking calibrate solve --in ${_calib_pairs} --mode b --json)
			set_tests_properties(
				tracking_calibrate_cli_solve PROPERTIES FIXTURES_REQUIRED calib_pairs PASS_REGULAR_EXPRESSION
				                                        "\"ok\":[ \t]*true"
				)
			# No calibration stored (a config dir that does not exist): the hello's camera_pose is
			# the default prior, the layout prior the Dashboard sizes its targets from.
			add_test(NAME tracking_calibrate_cli_watch
			         COMMAND ${CMAKE_COMMAND} -E env "XRT_PLUGIN_SEARCH_PATH=${_viewer_dir}" DXR_ALLOW_DEV_PLUGIN_PATHS=1 XRT_PREFERRED_TRACKING_PLUGIN_ID=sim-tracking
			                 DXR_TRACKING_SIM_TRACKING_ENABLE=1 DXR_TRACKING_SIM_TRACKING_CAMERA=1
			                 "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/tracking_calibrate_cli_none"
			                 $<TARGET_FILE:cli> tracking calibrate --screen E2E-1 --watch --json --count 3
			         )
			# No calibration stored (a config dir that does not exist): the answer is still a
			# pose, the default prior on top of a 194 mm-high panel (97 + 8 mm).
			add_test(NAME camera_calibration_cli_show_prior
			         COMMAND ${CMAKE_COMMAND} -E env
			                 "XDG_CONFIG_HOME=${CMAKE_CURRENT_BINARY_DIR}/camera_calibration_cli_none"
			                 $<TARGET_FILE:cli> camera calibration show --camera cam0 --screen S1 --panel-mm 344x194
			                 --json
			         )
			set_tests_properties(
				camera_calibration_cli_show_prior PROPERTIES PASS_REGULAR_EXPRESSION
				                                             "\"source\":[ \t]*\"default-prior\".*\"t_m\":[^]]*0\\.105"
				)
			set_tests_properties(
				tracking_calibrate_cli_watch PROPERTIES PASS_REGULAR_EXPRESSION
				                                        "\"tracks_camera_space\":true.*\"camera_pose\":{\"t_m\":\\[[^]]*\\],\"q\":\\[[^]]*\\],\"source\":\"default-prior\"}.*\"camera\":{\"key\":\"sim-tracking:webcam0\""
				)
		endif()
	endif()
	# Mirror pattern calibration: the solve verb on simulator files (no camera, nothing stored).
	if(TARGET cli)
		set(_mirror_fixtures "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/mirror_pose")
		add_test(NAME tracking_calibrate_mirror_cli_solve
		         COMMAND $<TARGET_FILE:cli> tracking calibrate mirror solve --in
		                 ${_mirror_fixtures}/default_seed1.json --json
		         )
		set_tests_properties(
			tracking_calibrate_mirror_cli_solve
			PROPERTIES PASS_REGULAR_EXPRESSION
			           "\"ok\":[ \t]*true.*\"solver_mode\":[ \t]*\"m\".*\"intrinsics\":.*\"pose_sigma\":"
			)
		# Too little tilt: refused (exit code 2), and the intrinsics are null.
		add_test(NAME tracking_calibrate_mirror_cli_refused
		         COMMAND $<TARGET_FILE:cli> tracking calibrate mirror solve --in ${_mirror_fixtures}/low_tilt.json
		                 --json
		         )
		set_tests_properties(
			tracking_calibrate_mirror_cli_refused
			PROPERTIES PASS_REGULAR_EXPRESSION "\"ok\":[ \t]*false.*\"status\":[ \t]*\"rejected_set\""
			           FAIL_REGULAR_EXPRESSION "\"intrinsics\":[ \t]*{"
			)
	endif()

	add_test(NAME tests_oxr_view_space_no_input_providers
		 COMMAND tests_oxr_view_space "[tracking_props_noproviders]" --success --allow-running-no-tests
		)
	set_tests_properties(
		tests_oxr_view_space_no_input_providers PROPERTIES ENVIRONMENT "DXR_INPUT_PROVIDERS=0"
		)

	add_test(NAME tests_oxr_view_space_mode_floor_off
		 COMMAND tests_oxr_view_space "[mode_floor_off]" --success --allow-running-no-tests
		)
	set_tests_properties(
		tests_oxr_view_space_mode_floor_off
		PROPERTIES ENVIRONMENT
			   "SIM_DISPLAY_OUTPUT=quad;SIM_DISPLAY_START_3D=1;DXR_MODE_FLOOR=0;DXR_PLUGIN_EXCLUSIVE=sim-display;DXR_TEST_ARM=mode_floor_off"
		)
endif()

# #1380 — the sim_input scripted NAVIGATION device: the hardware-free reference
# rig driver. Compiled straight into the unit (like tests_rig_composer above)
# rather than loaded as the plug-in DLL, because what is under test is the
# SCRIPT — pure functions of the requested timestamp — and not discovery: a
# loader-driven test could not pin determinism without a registry write.
# PROJECT_SOURCE_DIR, not CMAKE_SOURCE_DIR: the vendor plug-in's signing recipe
# builds this runtime as a SUB-PROJECT and a target_sources() path resolved
# against the wrong root is a hard configure error.
target_sources(
	tests_sim_input_nav PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_input/sim_input_nav.c
	)
target_include_directories(
	tests_sim_input_nav PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_input
			    ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
	)
target_link_libraries(tests_sim_input_nav PRIVATE xrt-interfaces aux_os)

# #2191 — the sim_input HAND script: placement relative to the display plane,
# HANDS / PINCH / HAND_DISTANCE_M, and the pinch-hold tip gap through the real
# u_hand_simulation. Pure functions, compiled straight in like the nav unit.
# The end-to-end placement check is tests_oxr_view_space_rig_hands.
target_sources(
	tests_sim_input_hands PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_input/sim_input_hand_script.c
	)
target_include_directories(
	tests_sim_input_hands PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_input
			      ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
	)
target_link_libraries(tests_sim_input_hands PRIVATE xrt-interfaces aux_math)

# net_input's NAV message + NAVIGATION setting (the rig role over the loopback
# wire, discovery spec §5.1). The provider sources are compiled straight in,
# without XRT_USING_RUNTIME_DLL, and the test plays the external feeder over a
# real loopback socket (ports 39470+, set through the PORT setting).
target_sources(
	tests_net_input_nav PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/net_input/net_input_hub.c
				    ${PROJECT_SOURCE_DIR}/src/xrt/drivers/net_input/net_input_plugin.c
	)
target_include_directories(
	tests_net_input_nav PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/net_input
			    ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
	)
target_link_libraries(tests_net_input_nav PRIVATE xrt-interfaces aux_util aux_os aux_math)
if(WIN32)
	target_link_libraries(tests_net_input_nav PRIVATE ws2_32)
endif()

# ADR-034 Amendment 8 -- the sim_stylus SCRIPT: the tip on / above the glass,
# the pressure ramp, the pen axes, the button and dock schedules. Pure C,
# compiled straight in like the hand script.
target_sources(
	tests_sim_stylus_script PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_stylus/sim_stylus_script.c
	)
target_include_directories(
	tests_sim_stylus_script PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_stylus
				${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
	)
target_link_libraries(tests_sim_stylus_script PRIVATE xrt-interfaces)

# sim_stylus MODE=mouse -- the pure half: monitor pick, pixel -> glass mapping,
# the pen state machine (force ramp, hover-height steps, double taps, dock,
# gate) and the Scroll Lock toggle tracker. No OS calls.
target_sources(
	tests_sim_stylus_mouse PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_stylus/sim_stylus_mouse.c
				       ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_stylus/sim_stylus_script.c
	)
target_include_directories(
	tests_sim_stylus_mouse PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_stylus
			       ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
	)
target_link_libraries(tests_sim_stylus_mouse PRIVATE xrt-interfaces)

# The gamepad input provider's mapping table (drivers/gamepad/gamepad_map.c):
# stick -> rig velocity with deadzone, the integrator, the button actions.
# Pure functions with no OS or device dependency, compiled straight into the
# unit like tests_sim_input_nav — what is under test is the POLICY the
# provider's devices trust, and it needs no pad.
target_sources(
	tests_gamepad_map PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/gamepad/gamepad_map.c
	)
target_include_directories(
	tests_gamepad_map PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/gamepad
			  ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
	)
target_link_libraries(tests_gamepad_map PRIVATE xrt-interfaces)
# #2472 -- the Sony pad HID report parsers + rumble builders the Windows HID
# reader trusts (drivers/gamepad/gamepad_hid_report.c). Pure byte layouts, so
# compiled straight in and run on every platform; no pad needed.
target_sources(
	tests_gamepad_hid_report
	PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/gamepad/gamepad_hid_report.c
	)
target_include_directories(
	tests_gamepad_hid_report PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/gamepad
				 ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
	)
target_link_libraries(tests_gamepad_hid_report PRIVATE xrt-interfaces)
# Dev probe (not a test, never built by default): reads the real Windows
# gamepad backend -- XInput + HID dispatch -- and prints the live reader and
# the pad state at 2 Hz for 15 s. `gamepad_backend_probe [--rumble]`.
if(WIN32)
	set(_gp ${PROJECT_SOURCE_DIR}/src/xrt/drivers/gamepad)
	add_executable(
		gamepad_backend_probe EXCLUDE_FROM_ALL
		gamepad_backend_probe.c ${_gp}/gamepad_backend_win.c ${_gp}/gamepad_backend_xinput.c
		${_gp}/gamepad_backend_hid_win.c ${_gp}/gamepad_hid_report.c
		)
	target_include_directories(
		gamepad_backend_probe PRIVATE ${_gp} ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
		)
	target_link_libraries(
		gamepad_backend_probe PRIVATE xrt-interfaces aux_util xinput9_1_0 hid setupapi
		)
	set_target_properties(gamepad_backend_probe PROPERTIES LINKER_LANGUAGE CXX)
	unset(_gp)
endif()
# The Ultraleap provider's display-plane mapping (drivers/ultraleap/ultraleap_map.c):
# relative (display heights, the default) and physical (measured mount) modes,
# radii / velocity gain, and the settings parse. Pure C with no LeapC
# dependency, compiled straight in — so it builds and runs on every box,
# including the CI ones that carry no Leap SDK and never build the plug-in.
target_sources(
	tests_ultraleap_map PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/ultraleap/ultraleap_map.c
	)
target_include_directories(
	tests_ultraleap_map PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/ultraleap
	)
# aux_math: the hand-frame re-expression (ul_map_joints_to_hand_frame) is pose math.
target_link_libraries(tests_ultraleap_map PRIVATE xrt-interfaces aux_math)
# #132 — the touch provider's gesture recogniser + rig/aim math, and the
# pointer-event ring it is fed from. Compiled straight in for the same reason
# as tests_sim_input_nav: what is under test is the mapping table (pure
# functions of the events and timestamps fed in), not discovery.
target_sources(
	tests_touch_gesture PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/touch_input/touch_gesture.c
	)
target_include_directories(
	tests_touch_gesture PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/touch_input
			     ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
	)
target_link_libraries(tests_touch_gesture PRIVATE xrt-interfaces aux_util aux_os)

# #1380 — the rig (navigation) role in the input arbiter. The arbiter is pure
# decision logic over a candidate table, so the unit compiles it straight in
# (like tests_comp_rear_budget does) rather than linking the target_lists
# library, which would drag the whole plug-in loader and its registry probing
# into a test that needs no plug-in, no device and no display.
# PROJECT_SOURCE_DIR, not CMAKE_SOURCE_DIR: the vendor plug-in's signing recipe
# builds this runtime as a SUB-PROJECT, and a target_sources() path resolved
# against the wrong root is a hard configure error.
target_sources(
	tests_input_arbiter_rig PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common/target_input_arbiter.c
	)
target_include_directories(
	tests_input_arbiter_rig PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common
	)
target_link_libraries(tests_input_arbiter_rig PRIVATE xrt-interfaces aux_os)

# ADR-054 N3d (#2051) — the arbiter's live re-rank: a PreferredPlugin flip and
# an Enabled = 0 withdrawal move the roles at once and bump generation_id.
# Same shape as tests_input_arbiter_rig (the arbiter compiled straight in).
target_sources(
	tests_input_arbiter_rerank PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common/target_input_arbiter.c
	)
target_include_directories(
	tests_input_arbiter_rerank PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common
	)
target_link_libraries(tests_input_arbiter_rerank PRIVATE xrt-interfaces aux_os)

# ADR-054 N7 (#2143) -- the optional hand-role floor: no qwerty pair means the
# hands fall to -1 (a lone provider is still arbitrated), and a live
# EmulatedControllers flip withdraws / re-admits an existing pair. Same shape.
target_sources(
	tests_input_arbiter_floor PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common/target_input_arbiter.c
	)
target_include_directories(
	tests_input_arbiter_floor PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common
	)
target_link_libraries(tests_input_arbiter_floor PRIVATE xrt-interfaces aux_os)

# ADR-034 Amendment 5 (#2181) — per-client role resolution: the overlay walk
# (pins only where the provider claims the family, presence-gated), per-client
# monotonic generations across a global re-rank, persist, Lock, enumerate,
# holders. Same shape as tests_input_arbiter_floor (the arbiter compiled in;
# the policy store faked through t_input_arbiter_set_policy).
target_sources(
	tests_input_arbiter_per_client PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common/target_input_arbiter.c
	)
target_include_directories(
	tests_input_arbiter_per_client PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common
	)
target_link_libraries(tests_input_arbiter_per_client PRIVATE xrt-interfaces aux_os)

# #1427 — the XR_DXR_weave handle-export latch rule. A pure boolean header with
# no runtime dependency (see tests_oxr_weave_latch.cpp for why the entry point
# itself is not host-drivable), so it needs the st_oxr include path and nothing
# else.
target_include_directories(
	tests_oxr_weave_latch PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
	)

# XR_DXR_mcp_tools result shaping (an XR_FALSE submit keeps the app's message as
# an isError result). Pure cJSON -- compiled straight in; aux_util brings cJSON.
target_sources(
	tests_oxr_mcp_app_result PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_mcp_app_result.c
	)
target_include_directories(
	tests_oxr_mcp_app_result PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
	)

# #1486 — the two xrEndFrame projection-layer viewCount rules (tight
# PRIMARY_STEREO vs the permissive body PRIMARY_MULTIVIEW_DXR and the
# DXR_VIEW_CONFIG_LEGACY rollback share). Pure integer decisions in a header, for
# the same reason as the weave latch above: the entry point needs a submitted
# frame, so only the rule is host-drivable.
target_include_directories(
	tests_oxr_view_config_rule PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
	)

# #1510 — the legacy mode floor and the compromise view scale it implies. Same
# reason as the two above: the real decision needs an instance, a system, a head
# device and a plug-in, so only the rule is host-drivable. It reads
# xrt_rendering_mode, hence xrt-interfaces (headers only).
target_include_directories(
	tests_oxr_legacy_mode_rule PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
	)
target_link_libraries(tests_oxr_legacy_mode_rule PRIVATE xrt-interfaces)

# #1499 — the GENERAL mode floor the legacy one above is now a wrapper over:
# "a session never runs in a mode it cannot fill", parameterised on the view
# count of the view configuration it began. Same header, same reason it is only
# the RULE that is host-drivable (the wiring needs an instance, a system, a head
# device and a plug-in), so the same include + xrt-interfaces and nothing else.
target_include_directories(
	tests_oxr_mode_fillable_rule PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
	)
target_link_libraries(tests_oxr_mode_fillable_rule PRIVATE xrt-interfaces)

# #2801 - what an in-process session is told when the compositor moved the
# rendering mode (the runtime's V / 0 / 1 keys on a runtime-owned window). Only
# the rule is host-drivable, like the two above; same include + xrt-interfaces.
target_include_directories(
	tests_oxr_mode_observed_rule PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
	)
target_link_libraries(tests_oxr_mode_observed_rule PRIVATE xrt-interfaces)

# The per-session hardware 2D/3D wish across a session end -> begin bounce
# (comp_multi_mode_wish.h): recorded while the render path is down, re-told to
# a reused (cached) display processor. Pure header, no device.
target_include_directories(
	tests_comp_multi_mode_wish PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/multi
	)

# #1631 — what XrSystemTrackingProperties advertises on a 3D display: the head's
# own flags OR the display processor's eye-tracking capability OR any tracked
# role device. Same reason as the three rules above that it is only the RULE
# which is host-drivable (the real answer needs an instance, a system, a head, a
# plug-in and role devices). Pure bools/uint32 over <stdbool.h>, so unlike those
# it needs no xrt-interfaces either -- the include is the whole dependency.
target_include_directories(
	tests_oxr_tracking_properties_rule PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
	)

# #2322 — which hosted sessions DXR_HOSTED_RAW_VIEWS reaches: header-only and
# bool-only like the rule above, so the include is the whole dependency.
target_include_directories(
	tests_oxr_hosted_raw_views_rule PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
	)

# ADR-034 Amendment 5 (#2181) — XR_DXR_input_providers event discipline: the
# setter's "should I queue the event" rule, header-only like the rules above.
target_include_directories(
	tests_oxr_input_providers_rule PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
	)
target_link_libraries(tests_oxr_input_providers_rule PRIVATE xrt-interfaces)

# One source of truth for the ACTIVE mode's per-view scale. The accessor is a
# static inline over xrt_device / xrt_rendering_mode, so headers are all it
# needs -- but it is the thing three hand-maintained overwrite sites used to do
# by hand, which is exactly why it is worth pinning.
target_link_libraries(tests_xrt_active_mode_scale PRIVATE xrt-interfaces)

# ADR-066 C1 -- sim_display's declared list, its OUTPUT config (Same as 2D by
# default) and start-up rule (sim_display_modes.h, header-only), run through
# the runtime's selection + a live remap (util/u_rendering_modes). No plug-in load.
target_link_libraries(tests_sim_display_modes PRIVATE xrt-interfaces)
target_include_directories(tests_sim_display_modes PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display)

# #1201 — the self-test rule that makes `display_dims` prove its number instead
# of printing it. A header of pure integer decisions (the probe that feeds it is
# Windows-only, the rule is not), so there is nothing to link but the include.
target_include_directories(tests_cli_dims_check PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/cli)

# Display dashboard phase 0 (ADR-051): the non-failing selftest rule "every
# VERIFIED claim has physical metres" (the 0 m screen trap). Header-only.
target_include_directories(tests_cli_metres_check PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/cli)
target_link_libraries(tests_cli_metres_check PRIVATE xrt-interfaces)

# `conv run`: the input downscale and the given intrinsics that follow it. Header-only.
target_include_directories(tests_cli_conv_run_math PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/cli)

# `conv warm <id>`: one verdict per task, never one per row. Header-only.
target_include_directories(tests_cli_conv_warm_plan PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/cli)
target_link_libraries(tests_cli_conv_warm_plan PRIVATE xrt-interfaces)

# `conv models fetch`: a shared licence announced once per run; `--model auto` =
# the model the provider's capability row names. Header-only.
target_include_directories(tests_cli_conv_models_pick PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/cli)
target_link_libraries(tests_cli_conv_models_pick PRIVATE xrt-interfaces displayxr::conversion_store)
set_target_properties(tests_cli_conv_models_pick PROPERTIES CXX_STANDARD 17)

# `conv models list`: the locally built model that suits this PC. Header-only.
target_include_directories(tests_cli_conv_models_recommend PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/cli)
target_link_libraries(tests_cli_conv_models_recommend PRIVATE xrt-interfaces displayxr::conversion_store)
set_target_properties(tests_cli_conv_models_recommend PROPERTIES CXX_STANDARD 17)

# perf-settings Phase 2A: the generated Tier 1/2 lever catalog behind
# `perf list --all` (scripts/gen_lever_catalog.py). Header-only data; aux_util
# (linked by the loop) supplies u_setting_is_managed for the managed-lever check.
target_include_directories(tests_cli_lever_catalog PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/cli)
target_link_libraries(tests_cli_lever_catalog PRIVATE xrt-interfaces)

# ADR-064 steps 2, 3 and 5: dxr-get's catalog model, plan and trust decisions,
# and the detached Ed25519 signature of a Linux asset (SHA-256: aux_util's
# u_sha256, which dxr-get compiles in as a source). get_core.c and
# get_sig.c have no OS calls (the machine comes in through a callback table
# the test fakes), so this runs on every platform.
set(_get_dir ${PROJECT_SOURCE_DIR}/src/xrt/targets/get)
set(_get_ext ${PROJECT_SOURCE_DIR}/src/external)
target_sources(
	tests_get_catalog
	PRIVATE ${_get_dir}/get_core.c ${_get_dir}/get_vendor_setup.c ${_get_dir}/get_sig.c ${_get_dir}/get_terms_text.c ${_get_ext}/monocypher/monocypher.c
		${_get_ext}/monocypher/monocypher-ed25519.c
	)
target_include_directories(
	tests_get_catalog PRIVATE ${_get_dir} ${_get_ext}/monocypher ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
	)
# std::filesystem: the detached-signature cases write a package and its .sig to a temporary directory.
set_target_properties(tests_get_catalog PROPERTIES CXX_STANDARD 17)

# ADR-064 step 5: the POSIX engine's receipt store and dpkg read, against a
# temporary directory.
if(NOT WIN32)
	add_executable(tests_get_posix tests_get_posix.cpp)
	target_link_libraries(tests_get_posix PRIVATE xrt-external-catch2 xrt-external-cjson aux_util)
	target_sources(
		tests_get_posix PRIVATE ${_get_dir}/get_store_posix.c ${_get_dir}/get_core.c ${_get_dir}/get_vendor_setup.c ${_get_dir}/get_sig.c
					${_get_ext}/monocypher/monocypher.c ${_get_ext}/monocypher/monocypher-ed25519.c
		)
	target_include_directories(
		tests_get_posix PRIVATE ${_get_dir} ${_get_ext}/monocypher ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
		)
	add_test(NAME tests_get_posix COMMAND tests_get_posix --success)
else()
	# The kept copy of an accepted licence text (Windows only; self-contained).
	target_sources(tests_get_catalog PRIVATE ${_get_dir}/get_terms_store.c)
	target_link_libraries(tests_get_catalog PRIVATE bcrypt advapi32 wtsapi32 shell32 ole32)
endif()

# `dxr-get vendor-setup`: which vendor installer may be started. On Windows it
# also runs the real file, Authenticode and process code (get_vendor_setup_win.c).
target_sources(tests_get_vendor_setup PRIVATE ${_get_dir}/get_vendor_setup.c ${_get_dir}/get_vendor_run.c)
target_include_directories(tests_get_vendor_setup PRIVATE ${_get_dir} ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary)
set_target_properties(tests_get_vendor_setup PROPERTIES CXX_STANDARD 17)
if(WIN32)
	target_sources(
		tests_get_vendor_setup PRIVATE ${_get_dir}/get_vendor_setup_win.c ${_get_dir}/get_verify_win.c
					       ${_get_dir}/get_http_win.c ${_get_dir}/get_detect_win.c
		)
	target_link_libraries(tests_get_vendor_setup PRIVATE setupapi winhttp wintrust crypt32 bcrypt shell32 ole32 advapi32)
	target_compile_definitions(
		tests_get_vendor_setup PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS
		)
endif()

# ADR-064 step 4: `displayxr-cli catalog`. The fake engine is a test binary the
# test names in the ops table; the CLI has no such override (cli_catalog.h).
if(TARGET tests_cli_catalog)
	add_executable(tests_cli_catalog_fake_get tests_cli_catalog_fake_get.c)
	target_link_libraries(tests_cli_catalog PRIVATE cli_catalog xrt-external-cjson)
	target_compile_definitions(
		tests_cli_catalog PRIVATE "FAKE_DXR_GET=\"$<TARGET_FILE:tests_cli_catalog_fake_get>\""
		)
	add_dependencies(tests_cli_catalog tests_cli_catalog_fake_get)
	# get_log_channel.h: the fake engine reports through the same pipe code as dxr-get.
	target_include_directories(
		tests_cli_catalog_fake_get PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/get
		)
	target_include_directories(tests_cli_catalog PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/get)
	# Windows: the REAL engine too, for what only it can show (it takes no log
	# path, refuses control characters, ignores the dev switches, reads a
	# non-ASCII --catalog path). Not in a test-root-key build, which is not
	# the engine that ships.
	if(TARGET dxr-get AND NOT DXR_GET_TEST_ROOT_KEY)
		target_compile_definitions(tests_cli_catalog PRIVATE "REAL_DXR_GET=\"$<TARGET_FILE:dxr-get>\"")
		add_dependencies(tests_cli_catalog dxr-get)
	endif()
endif()

if(TARGET tests_cli_report)
	target_link_libraries(tests_cli_report PRIVATE cli_report xrt-external-cjson)
endif()

# N3a (ADR-054): the `input list` prediction rule — PreferredPlugin over
# ProbeOrder, Enabled=0 never predicted — and the provider-id check behind
# `input enable|disable|use`. Header-only; the loader header it includes is
# only used for the descriptor struct.
target_include_directories(
	tests_cli_input_predict PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/cli ${PROJECT_SOURCE_DIR}/src/xrt/targets/common
	)
target_link_libraries(tests_cli_input_predict PRIVATE xrt-interfaces)

# #2782: the macOS AppKit pump's key character -> Win32 VK code mapping. Plain C
# with no AppKit dependency, so it runs on every platform.
target_sources(tests_ipc_macos_keys PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/ipc/server/ipc_server_macos_keys.c)
target_include_directories(tests_ipc_macos_keys PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/ipc/server)

# N3b (ADR-054): the `dp list` twin — PreferredPlugin over ProbeOrder among
# ENABLED plug-ins, a disabled one never predicted (the fallback takes over),
# and the registered gate behind `dp enable|disable`. Header-only.
target_include_directories(
	tests_cli_dp_predict PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/cli ${PROJECT_SOURCE_DIR}/src/xrt/targets/common
	)
target_link_libraries(tests_cli_dp_predict PRIVATE xrt-interfaces)

# The shared `<class> set` / `options` verbs' pure pieces (cli_option_parse.h,
# header-only): the `set ... --stdin` argument rule, the one-line value reader
# behind it, and the INTERIM enum-values rule of `options --json`.
target_include_directories(tests_cli_option_parse PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/cli)

# Android late-weave / repaint pacing (#868/#902). The vblank grid is
# header-only and deliberately free of Vulkan and DXGI types — that is what
# lets its drift / staleness / mode-switch logic be tested on the host, where
# those bugs are actually findable.
target_include_directories(tests_comp_vblank_grid PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# ADR-067 R8 -- desktop-Linux engine: whose display processor answers a locate for
# a window object, over the Windows service's comp_weave_eye_cross_pick. Pure
# headers, built everywhere (tests_comp_weave_windows is D3D11-only).
target_include_directories(
	tests_comp_multi_weave_eye_pick PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
	)
# #902 desktop Linux: window-system presentation feedback -> vblank grid.
# Header-only decisions on top of the grid, same include path, nothing to link.
target_include_directories(tests_comp_present_feedback PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #2068: self-correcting late-weave deadlines on a composited desktop. Header-only.
target_include_directories(tests_comp_late_weave_adapt PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #2337: the hub's after-the-wait slot pick and its judder guard. Header-only.
target_include_directories(tests_comp_copy_wait PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
target_include_directories(tests_comp_late_pick PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #2068: windowed #206 residual statistics. Header-only.
target_include_directories(tests_comp_residual_window PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# XR_DXR_weave v21: the #206 residual from a present-owner's present feedback. Header-only.
target_include_directories(
	tests_comp_weave_present_feedback PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
)
# XR_DXR_weave v24: the published prediction + display times (desktop-Linux route). Header-only.
target_include_directories(tests_comp_weave_pf_publish PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #3197: the same prediction on a route that presents its own weaves (Android vk_native). Header-only.
target_include_directories(tests_comp_scanout_forecast PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# Android weave route: per-stage timing window + handler-thread nice ladder. Header-only.
target_include_directories(tests_comp_weave_stage_stats PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #2068: feedback pacing (wait / slip / backoff). Header-only.
target_include_directories(tests_comp_feedback_pace PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #2119: present_wait depth governor (lag floor + slip machine). Header-only.
target_include_directories(tests_comp_late_weave_depth PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #2635: present-hook re-entry detection (detour decode + stack match). Header-only.
target_include_directories(tests_comp_present_hook PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #2637: hosted-window adoption policy (DXR_WIN32_ADOPT_OWN_WINDOW). Header-only.
target_include_directories(tests_comp_adopt_window_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #2629: grid late-weave FIFO queue drain. Header-only.
target_include_directories(tests_comp_queue_drain PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #2629: grid late-weave one-weave-per-vblank target. Header-only.
target_include_directories(tests_comp_grid_rate_cap PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #2629: grid late-weave AIM/THROUGHPUT pacing + weave budget. Header-only.
target_include_directories(tests_comp_grid_pace_mode PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #1748 -- the move-sync tag encode is a header-only function in vk_native.
target_include_directories(tests_comp_wl_move_sync_tag PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# #2356 -- which frames may take the non-blocking hand-off. Header-only.
target_include_directories(tests_comp_vk_async_handoff PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# ADR-027 tier-1 dispatch (#1331). Header-only pure logic -- no compositor
# library, no graphics API, no device -- so it needs the include path and
# nothing else.
target_include_directories(tests_comp_zone_tier1 PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
target_include_directories(tests_comp_lazy_transparency PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)

# #1504 / #1513 -- the acquire/wait/release ring the vk_native, OpenGL and Metal
# swapchains all share. Same shape as the two above: a header of pure index
# bookkeeping, so the CTS acquire sequence is reproducible with no graphics
# device and no window. Unconditional now that three backends depend on it.
target_include_directories(
	tests_comp_swapchain_ring PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
	)
target_link_libraries(tests_comp_swapchain_ring PRIVATE xrt-interfaces)

# #1401 -- the OEM container-scaled tell. The C copy is a header of pure integer
# arithmetic (deliberately NOT gated on XRT_OS_ANDROID, so it is testable here);
# the fourth copy lives in the aux AAR and cannot be linked, so the test READS
# the Java source and evaluates its expression. PROJECT_SOURCE_DIR, not
# CMAKE_SOURCE_DIR: the vendor plug-in's signing recipe builds this runtime as a
# sub-project, and a path resolved against the wrong root is a hard error there.
target_include_directories(
	tests_aux_mini_window_tell PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
	)
target_compile_definitions(
	tests_aux_mini_window_tell
	PRIVATE
		"DXR_MINI_WINDOW_LAYOUT_JAVA=\"${PROJECT_SOURCE_DIR}/src/xrt/auxiliary/android/src/main/java/org/freedesktop/monado/auxiliary/MiniWindowLayout.java\""
	)

# XR_DXR_depth_budget (#1364) -- the per-session runner every native compositor
# drives. Compiled straight into the unit rather than linked from comp_util,
# which is Vulkan-gated and would drag the whole render library into a test that
# needs no GPU, no window and no plug-in: a synthetic BGRA preview stands in for
# the display processor.
# PROJECT_SOURCE_DIR, not CMAKE_SOURCE_DIR: the vendor plug-in's signing recipe builds
# this runtime as a SUB-PROJECT (the plug-in repo is the top-level source dir), and a
# target_sources() path that resolves against the wrong root is a hard configure
# error (leia-plugin v2.6.16 shipped unsigned because of it). Include dirs elsewhere
# in this file tolerate the wrong root; a source file does not.
target_sources(
	tests_comp_rear_budget PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_rear_budget.c
	)
target_include_directories(tests_comp_rear_budget PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
target_link_libraries(tests_comp_rear_budget PRIVATE xrt-interfaces aux_os xrt-external-stb)

# Multi-screen M2: the segment table, the per-segment 1:1 policy and the DP
# lifecycle hysteresis. Pure math -- compiled into the unit like
# tests_comp_rear_budget instead of linking the Vulkan-gated comp_util.
target_sources(tests_comp_segments PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_segments.c)
# ADR-047 Amendment 10: comp_segments_view_size.h (header-only) next to the pure screen-mode rules.
target_include_directories(tests_u_screen_modes PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
# ADR-047 Amendment 10: comp_segments_view_size_update_for_window cuts its own table (comp_segments_compute).
target_sources(tests_u_screen_modes PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_segments.c)
target_include_directories(tests_comp_segments PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
target_link_libraries(tests_comp_segments PRIVATE xrt-interfaces aux_util)
# ADR-047 Amendment 10 on macOS: the in-process Metal compositor's segment
# geometry on a 2x + 1x desktop (comp_metal_segments_geom.h, header-only, no Metal).
target_sources(tests_comp_metal_segments_geom PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_segments.c)
target_include_directories(tests_comp_metal_segments_geom PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
target_link_libraries(tests_comp_metal_segments_geom PRIVATE xrt-interfaces aux_util)

# #2370: the windowless D3D11 DP rule shared by the native texture tier and the
# hub's client-presents strategy (header-only).
target_include_directories(tests_dp_windowless_d3d11 PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
target_link_libraries(tests_dp_windowless_d3d11 PRIVATE xrt-interfaces)

# #2382: its D3D12 twin (the native D3D12 tier's bound texture session).
target_include_directories(tests_dp_windowless_d3d12 PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
target_link_libraries(tests_dp_windowless_d3d12 PRIVATE xrt-interfaces)

# #2721: its Vulkan and OpenGL twins (the vk_native / GL tiers' bound texture session).
target_include_directories(tests_dp_windowless_vk PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
target_link_libraries(tests_dp_windowless_vk PRIVATE xrt-interfaces)
target_include_directories(tests_dp_windowless_gl PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
target_link_libraries(tests_dp_windowless_gl PRIVATE xrt-interfaces)

# ADR-060: the texture target binding's one resolve (header-only math).
target_include_directories(tests_comp_texture_target PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
target_link_libraries(tests_comp_texture_target PRIVATE xrt-interfaces aux_util)
# #2721: which listed screens take a texture target off the one-DP Vulkan / GL weave.
target_include_directories(tests_comp_texture_target_screens PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
target_link_libraries(tests_comp_texture_target_screens PRIVATE xrt-interfaces aux_util)

# #2218 item 6: the desktop-Linux service's XR_DXR_weave present-owner woven per
# screen — the window placed against the screens in one pixel frame, the table
# cut from it, who weaves each part, and the change classification a hotplug /
# re-claim takes. Pure math, compiled into the unit (comp_util is Vulkan-gated).
target_sources(
	tests_comp_weave_screens PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_weave_screens.c
	${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_segments.c
	)
target_include_directories(tests_comp_weave_screens PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
target_link_libraries(tests_comp_weave_screens PRIVATE xrt-interfaces aux_util)

# Multi-screen M3 — per-segment views: the pure geometry oxr_session_locate_views
# composes (oxr_segment_views.c) plus the shared Kooima core it feeds (aux_math
# carries displayxr-common), so two screens' frusta are asserted end to end.
target_sources(tests_oxr_segment_views PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_segment_views.c)
target_include_directories(tests_oxr_segment_views PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr)
target_link_libraries(tests_oxr_segment_views PRIVATE xrt-interfaces aux_math)

# Multi-screen on the service / IPC path (ADR-047 Amendment 3): the routed-view
# mosaic placement and the change-only table publish (compositor/util), the
# client's change-only routing send (oxr), and -- where the IPC protocol is
# generated -- that the two new wire messages fit one IPC buffer.
target_sources(tests_segments_ipc PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_segments.c)
target_include_directories(
	tests_segments_ipc PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
	${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
	)
target_link_libraries(tests_segments_ipc PRIVATE xrt-interfaces aux_util)
if(TARGET ipc_shared)
	target_link_libraries(tests_segments_ipc PRIVATE ipc_shared)
	target_compile_definitions(tests_segments_ipc PRIVATE DXR_TESTS_HAVE_IPC_PROTOCOL)
endif()

# ADR-052 -- the workspace on N screens: which screens present, the anchor-screen
# placement mapping, the window -> presenter split and the workspace-pixel
# cursor space. Pure math, compiled into the unit (comp_util is Vulkan-gated).
# + the state tracker's per-segment geometry, so a per-screen-views table
# (ADR-052 D2) is checked against what the client frames from it.
target_sources(
	tests_comp_workspace_screens PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_workspace_screens.c
	${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_segments.c
	${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_segment_views.c
	)
target_include_directories(
	tests_comp_workspace_screens PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
	${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
	)
target_link_libraries(tests_comp_workspace_screens PRIVATE xrt-interfaces aux_util)

if(TARGET ipc_shared)
	target_sources(
		tests_workspace_screens_ipc
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_workspace_screens.c
			${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_segments.c
		)
	target_include_directories(
		tests_workspace_screens_ipc PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
		${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
		)
	target_link_libraries(tests_workspace_screens_ipc PRIVATE xrt-interfaces aux_util ipc_shared xrt-external-openxr)
endif()

if(TARGET tests_ipc_pipe_read_timeout)
	target_link_libraries(tests_ipc_pipe_read_timeout PRIVATE xrt-interfaces aux_util ipc_shared)
endif()

# XR_DXR_weave v19 (#1884, ADR-047 Amendment 4): a present-owner's weave rects
# split per screen -- the segment table (compositor/util), the per-rect parts
# the client cuts from it (aux util, header-only) and, where the IPC protocol
# is generated, the weave_get_segments reply carrying every screen's eyes.
# Amendment 4 addendum: which screen frames an element's views (aux util), its
# window metrics cross-checked against the per-segment views' own
# (oxr_segment_views.c), and the submit reply's cheap split signal.
target_sources(
	tests_weave_segments PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_segments.c
	${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_segment_views.c
	)
target_include_directories(
	tests_weave_segments PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
	${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
	)
target_link_libraries(tests_weave_segments PRIVATE xrt-interfaces aux_util)
if(TARGET ipc_shared)
	target_link_libraries(tests_weave_segments PRIVATE ipc_shared)
	target_compile_definitions(tests_weave_segments PRIVATE DXR_TESTS_HAVE_IPC_PROTOCOL)
endif()

# Multi-screen M4 — DXR_SCREEN_PLUGIN (per-screen plug-in pin) and the per-monitor
# winner rule of the DP registry, pure functions of target_screen_pin.c.
target_sources(tests_target_screen_pin PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common/target_screen_pin.c)
target_include_directories(tests_target_screen_pin PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common)

if(TARGET target_workspace_config)
	target_link_libraries(tests_service_workspace_config PRIVATE target_workspace_config xrt-external-cjson)
endif()
if(TARGET tests_service_client_class)
	target_sources(
		tests_service_client_class PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/service/service_client_class.c
		)
	# Compiled without the orchestrator (a service-target-only unit): the
	# manifest registry is the source of truth here.
	target_compile_definitions(tests_service_client_class PRIVATE SERVICE_CLIENT_CLASS_NO_ORCHESTRATOR)
	target_link_libraries(tests_service_client_class PRIVATE target_workspace_config xrt-interfaces)
endif()
if(TARGET tests_service_orchestrator_linux)
	target_sources(
		tests_service_orchestrator_linux
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/service/service_orchestrator.c
		)
	target_link_libraries(
		tests_service_orchestrator_linux PRIVATE target_workspace_config xrt-interfaces aux_os xrt-pthreads
		)
	# The chord forward to a running controller, against a recording stand-in
	# of the controller-key queue header (keeps the IPC server out of the test).
	target_include_directories(
		tests_service_orchestrator_linux PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/fake_controller_key
		)
	target_sources(
		tests_service_hotkey_linux PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/service/service_hotkey_linux.c
		)
	target_link_libraries(
		tests_service_hotkey_linux PRIVATE target_workspace_config xrt-interfaces aux_os xrt-pthreads
		)
endif()

if(TARGET tests_service_drm_hotplug_linux)
	target_sources(
		tests_service_drm_hotplug_linux
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/service/service_drm_hotplug_linux.c
		        ${PROJECT_SOURCE_DIR}/src/xrt/targets/service/service_display_layout_linux.c
		)
	target_include_directories(
		tests_service_drm_hotplug_linux PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/service
		)
	target_link_libraries(tests_service_drm_hotplug_linux PRIVATE xrt-interfaces aux_util xrt-pthreads)
endif()

# The hotkey worker's GNOME-extension backend against a fake WorkspaceHotkey1
# on a PRIVATE session bus (dbus-run-session; python3-gi plays the extension).
# Registered only where all three exist, so a bare build host just skips it.
if(TARGET tests_service_hotkey_linux AND XRT_HAVE_DBUS)
	find_program(DXR_DBUS_RUN_SESSION dbus-run-session)
	find_package(Python3 COMPONENTS Interpreter QUIET)
	if(DXR_DBUS_RUN_SESSION AND Python3_Interpreter_FOUND)
		execute_process(
			COMMAND ${Python3_EXECUTABLE} -c "from gi.repository import Gio"
			RESULT_VARIABLE _dxr_py_gi
			OUTPUT_QUIET ERROR_QUIET
			)
		if(_dxr_py_gi EQUAL 0)
			add_executable(
				tests_service_hotkey_linux_dbus tests_service_hotkey_linux_dbus.cpp
				${PROJECT_SOURCE_DIR}/src/xrt/targets/service/service_hotkey_linux.c
				)
			target_compile_definitions(tests_service_hotkey_linux_dbus PRIVATE SERVICE_HOTKEY_HAVE_DBUS)
			target_include_directories(tests_service_hotkey_linux_dbus SYSTEM PRIVATE ${DBUS_INCLUDE_DIRS})
			target_link_libraries(
				tests_service_hotkey_linux_dbus
				PRIVATE xrt-external-catch2
					aux_util
					target_workspace_config
					xrt-interfaces
					aux_os
					xrt-pthreads
					xrt-external-cjson
					${DBUS_LIBRARIES}
				)
			add_test(
				NAME tests_service_hotkey_linux_dbus
				COMMAND
					${DXR_DBUS_RUN_SESSION} -- ${Python3_EXECUTABLE}
					${CMAKE_CURRENT_SOURCE_DIR}/fake_workspace_hotkey_ext.py
					$<TARGET_FILE:tests_service_hotkey_linux_dbus> --success
				)
		endif()
	endif()
endif()

if(XRT_HAVE_D3D11)
	target_link_libraries(tests_aux_d3d_d3d11 PRIVATE aux_d3d)
	# ADR-037 §2 render-adapter resolver — DXGI enumeration plus a driverless
	# feature-level probe; no compositor, no window, no panel.
	target_link_libraries(tests_aux_d3d_render_adapter PRIVATE aux_d3d)
	# #918 bridge-plane transport policy — a header of pure decisions, no D3D
	# link needed (the point of extracting it was that none of these need a GPU).
	target_include_directories(
		tests_comp_xbridge_plane_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/xbridge
		)
	# #918 Phase 3 — the split's activation decision. Pure C, no device, no
	# graphics types at all (the reason it was extracted), so the unit links the
	# gate's own static lib and nothing else.
	target_include_directories(
		tests_comp_split_gate PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/xbridge
		)
	if(TARGET comp_xbridge)
		target_link_libraries(tests_comp_split_gate PRIVATE comp_xbridge)
	endif()
	# #3118 — the hub follows the window's screen: the tie rule, the dwell, the
	# drag rule and the failure latch. Pure C, the same shape as the gate's unit.
	target_include_directories(
		tests_comp_hub_follow PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/xbridge
		${PROJECT_SOURCE_DIR}/src/xrt/auxiliary
		)
	if(TARGET comp_xbridge)
		target_link_libraries(tests_comp_hub_follow PRIVATE comp_xbridge)
	endif()
	# #3118 — the service's twin: which device an app window's presenter lives on.
	target_include_directories(
		tests_comp_service_placement PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/xbridge
		)
	if(TARGET comp_xbridge)
		target_link_libraries(tests_comp_service_placement PRIVATE comp_xbridge)
	endif()
	# #1414 — which DP answers a client's eye query (and therefore whether an
	# IPC rig locate reports rig_applied != 0). Pure decisions, extracted out of
	# the service unit for exactly this reason: no device, no window, no panel,
	# so the submit-less-client regression is assertable in ctest. The ipc
	# include is for IPC_VIEW_RIG_NONE alone.
	target_include_directories(
		tests_comp_eye_dp_policy
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
			${PROJECT_SOURCE_DIR}/src/xrt/ipc
		)
	target_link_libraries(tests_comp_eye_dp_policy PRIVATE xrt-interfaces)
	# #814 / #2416 -- the hardware-2D teardown failsafe's decision (incl. the
	# controller-lost pass). Pure header, no device.
	target_include_directories(
		tests_comp_failsafe_2d_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# The D3D11 service's panel-DP eye-tracking mode (MANAGED / MANUAL) across
	# holders. Pure header, no device.
	target_include_directories(
		tests_comp_eye_mode_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# #3100 -- who may publish a weave wish under a workspace controller (the
	# foreground-override client only) and when it is withdrawn. Pure header,
	# no device.
	target_include_directories(
		tests_comp_override_wish_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# #3105 -- when the render thread repeats a quiet client's wish publish.
	# Pure header, no device.
	target_include_directories(
		tests_comp_wish_replay_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# browser-pvt#473 -- the panel lease, checked again when a queued mode
	# transition is applied, and which queued ones merge. Pure header, no device.
	target_include_directories(
		tests_comp_mode_lease_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# ADR-067 R3 -- several weave windows on one session: the window table, what a
	# submit for a window does, and the session's one list of areas. Pure header.
	target_include_directories(
		tests_comp_weave_windows PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# ADR-067 R4 -- the [weave_mask] diagnostic line. Pure header.
	target_include_directories(
		tests_comp_weave_mask_log PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# When the render thread replays a mode request that was denied NOT_FOCUSED
	# before the focus reached the client's session state. Pure header, no device.
	target_include_directories(
		tests_comp_mode_request_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# #3105 -- when the shared panel DP stops asking for 3D over a flat client.
	# Pure header, no device.
	target_include_directories(
		tests_comp_panel_vote_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# #3200 -- when an app window that does not hold the panel is repainted flat
	# under the output-device split. Pure header, no device.
	target_include_directories(
		tests_comp_flat_repaint_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# #3134 -- the primary screen's lens while the presenter's window is on another
	# screen, and which screen weaves it. Pure header, no device.
	target_include_directories(
		tests_comp_primary_lens_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		                                       ${PROJECT_SOURCE_DIR}/src/xrt/compositor
		)
	# #3134 -- a client-presents session's output ring follows its window's size.
	target_include_directories(
		tests_comp_client_present_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/client
		)
	# #3100 -- which clients are weave present-owners, whose windows the
	# service never parks. Pure header, no device.
	target_include_directories(
		tests_comp_present_owner_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# #3118 -- a frame-latency slot belongs to a chain generation, never to a swap
	# chain address. Pure header, no device.
	target_include_directories(
		tests_comp_present_pace PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# The forward horizon's known terms (presentation mode, present queue) and the
	# chain generation they belong to. No device, no window.
	target_include_directories(tests_comp_horizon_terms PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
	# IPC handle drag snap -- when the service may snap a client's window.
	# Pure header, no device.
	target_include_directories(
		tests_comp_app_snap_policy PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	# Phase 2 — comp_d3d11_client.cpp now references the
	# comp_ipc_client_compositor_{get,set}_workspace_sync_fence{,_value}
	# bridge symbols defined in ipc_client_compositor.c. Add ipc_client to
	# the link line so the unit test binary resolves them.
	target_link_libraries(tests_comp_client_d3d11 PRIVATE comp_client comp_mock ipc_client)
endif()

if(WIN32 AND (XRT_HAVE_D3D11 OR XRT_HAVE_D3D12))
	# The shader strings are a header of embedded HLSL — no compositor library
	# to link, only the compiler/reflection the units themselves use.
	target_include_directories(
		tests_comp_masked_composite_shaders PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
		)
	target_link_libraries(tests_comp_masked_composite_shaders PRIVATE d3dcompiler)
endif()

if(WIN32 AND XRT_HAVE_D3D11)
	# #1601 — same setup: both shader sets are headers of embedded HLSL, so
	# there is no compositor library to link, only the compiler/reflection.
	target_include_directories(
		tests_comp_layer_array_shaders PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
		)
	target_link_libraries(tests_comp_layer_array_shaders PRIVATE d3dcompiler)

	target_include_directories(
		tests_comp_layer_array_warp PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
		)
	target_link_libraries(tests_comp_layer_array_warp PRIVATE d3dcompiler d3d11)

	# #1602 — draws through d3d_shared/comp_equirect2_shaders.h, reached via
	# the in-process d3d11/d3d11_layer_shaders.h. Still header-only HLSL, so
	# again no compositor library to link.
	target_include_directories(
		tests_comp_layer_equirect2_warp PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
		)
	target_link_libraries(tests_comp_layer_equirect2_warp PRIVATE d3dcompiler d3d11)

	# #3129 — the target and the two Win32 helpers it uses, compiled straight
	# in: linking comp_d3d11 would pull in the whole in-process compositor.
	target_sources(
		tests_comp_d3d11_lazy_chain_child
		PRIVATE
			${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11/comp_d3d11_target.cpp
			${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_child_window_win.cpp
			${PROJECT_SOURCE_DIR}/src/xrt/compositor/util/comp_present_hook_win.cpp
		)
	target_include_directories(
		tests_comp_d3d11_lazy_chain_child PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
		)
	target_link_libraries(
		tests_comp_d3d11_lazy_chain_child
		PRIVATE
			xrt-interfaces
			aux_os
			d3d11
			dxgi
			dcomp
		)
	set_tests_properties(tests_comp_d3d11_lazy_chain_child PROPERTIES TIMEOUT 120)

	# The output composite unit alone, compiled straight in: it borrows its
	# device and needs nothing else of the compositor.
	target_sources(
		tests_comp_outcomp_plane_probe_warp
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11/comp_d3d11_outcomp.cpp
		)
	target_include_directories(
		tests_comp_outcomp_plane_probe_warp PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor
							    ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11
		)
	target_link_libraries(tests_comp_outcomp_plane_probe_warp PRIVATE xrt-interfaces d3dcompiler d3d11)

	# #1956 — header-only policy from the service directory; aux_d3d for
	# d3d_dxgi_formats.h (+ its Vulkan format constants), xrt-interfaces for the
	# swapchain usage bits.
	target_include_directories(
		tests_comp_d3d11_service_formats PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
		)
	target_link_libraries(tests_comp_d3d11_service_formats PRIVATE aux_d3d xrt-interfaces d3d11 dxgi)
	if(TARGET tests_comp_gl_d3d11_depth)
		target_include_directories(
			tests_comp_gl_d3d11_depth PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor/d3d11_service
							  ${PROJECT_SOURCE_DIR}/src/xrt/compositor
			)
		target_link_libraries(tests_comp_gl_d3d11_depth PRIVATE aux_d3d aux_ogl xrt-interfaces d3d11 dxgi)
	endif()
	if(XRT_HAVE_D3D12)
		target_compile_definitions(tests_comp_d3d11_service_formats PRIVATE DXR_TEST_HAVE_D3D12)
		target_link_libraries(tests_comp_d3d11_service_formats PRIVATE d3d12)
	endif()
endif()

if(XRT_HAVE_D3D12)
	# #573 — comp_d3d12_client.cpp now references the
	# comp_ipc_client_compositor_get_transparent_output{,_fence} bridge symbols
	# defined in ipc_client_compositor.c. Add ipc_client (same as d3d11 above).
	target_link_libraries(tests_comp_client_d3d12 PRIVATE comp_client comp_mock ipc_client)
	target_link_libraries(tests_comp_d3d12_swapchain_format PRIVATE aux_d3d d3d12)
endif()

if(XRT_HAVE_VULKAN)
	# Phase 2 — comp_vk_client.c references the
	# comp_ipc_client_compositor_{get,set}_workspace_sync_fence{,_value}
	# bridge symbols defined in ipc_client_compositor.c (same setup as
	# tests_comp_client_d3d11 above).
	target_link_libraries(
		tests_comp_client_vulkan PRIVATE comp_client comp_mock comp_util aux_vk ipc_client
		)
	target_link_libraries(tests_uv_to_tangent PRIVATE comp_render)
endif()
if(TARGET tests_vk_dmabuf)
	target_link_libraries(tests_vk_dmabuf PRIVATE comp_util aux_vk)
endif()
if(TARGET tests_comp_segments_home_gone)
	target_link_libraries(tests_comp_segments_home_gone PRIVATE comp_vk_segs comp_util aux_vk)
	target_include_directories(tests_comp_segments_home_gone PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
endif()
if(TARGET tests_comp_vk_equirect2_draw)
	# The generated SPIR-V headers (shaders/equirect2.*.h) live in
	# comp_vk_native's binary dir; the packer header in its source dir.
	get_target_property(_vk_native_bin comp_vk_native BINARY_DIR)
	target_include_directories(
		tests_comp_vk_equirect2_draw PRIVATE ${_vk_native_bin} ${PROJECT_SOURCE_DIR}/src/xrt/compositor
		)
	add_dependencies(tests_comp_vk_equirect2_draw comp_vk_native)
	target_link_libraries(tests_comp_vk_equirect2_draw PRIVATE xrt-interfaces Vulkan::Vulkan)
endif()

if(XRT_FEATURE_OPENXR)
	target_link_libraries(
		tests_input_transform PRIVATE st_oxr xrt-interfaces xrt-external-openxr
		)
endif()
if(_have_opengl_test)
	# #573 — on Windows comp_gl_win32_client.c references the
	# comp_ipc_client_compositor_get_transparent_output{,_fence} bridge symbols
	# defined in ipc_client_compositor.c. Add ipc_client (same as d3d11 above).
	target_link_libraries(
		tests_comp_client_opengl PRIVATE comp_client comp_mock aux_ogl SDL2::SDL2
		)
	if(WIN32)
		target_link_libraries(tests_comp_client_opengl PRIVATE ipc_client)
	endif()
	target_include_directories(tests_comp_client_opengl PRIVATE SDL2::SDL2)
endif()

if(XRT_HAVE_VULKAN AND XRT_HAVE_D3D11)
	target_link_libraries(tests_aux_d3d_d3d11 PRIVATE comp_util aux_vk)
endif()

# #1699 — the IPC protocol generator. weave_submit_dmabuf is the first call with
# BOTH in_handles and out_handles; this pins the optional per-handle "name" key
# that keeps the two parameter sets of the client proxy from colliding, and the
# shape of the generated client/server code for that call. Pure Python, no build
# dependency.
add_test(NAME tests_ipc_proto COMMAND ${PYTHON_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests_ipc_proto.py
					 ${PROJECT_SOURCE_DIR}/src/xrt/ipc/shared
	)

# ADR-053 S5: the reference view synthesis' pure math lives in aux_util
# (u_conv_viewsyn), which every unit links; no graphics API.
if(TARGET tests_conv_host_lane_d3d11)
	target_link_libraries(tests_conv_host_lane_d3d11 PRIVATE comp_d3d11_conv_host_lane d3d11 dxgi)
endif()
if(TARGET tests_conv_d3d11_xproc)
	add_executable(tests_conv_d3d11_xproc_helper tests_conv_d3d11_xproc_helper.cpp)
	target_link_libraries(tests_conv_d3d11_xproc_helper PRIVATE d3d11 dxgi)
	target_link_libraries(tests_conv_d3d11_xproc PRIVATE d3d11 dxgi)
	target_compile_definitions(
		tests_conv_d3d11_xproc
		PRIVATE "CONV_D3D11_XPROC_HELPER=\"$<TARGET_FILE:tests_conv_d3d11_xproc_helper>\""
		)
	add_dependencies(tests_conv_d3d11_xproc tests_conv_d3d11_xproc_helper)
endif()
if(TARGET comp_d3d11_conv_viewsyn)
	target_link_libraries(tests_conv_viewsyn_d3d11 PRIVATE comp_d3d11_conv_viewsyn d3d11)
endif()
if(TARGET tests_conv_viewsyn_vk)
	target_link_libraries(tests_conv_viewsyn_vk PRIVATE comp_vk_conv_viewsyn comp_util aux_vk)
endif()
if(TARGET tests_stereo_remap_vk)
	target_include_directories(tests_stereo_remap_vk PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/fixtures)
	target_link_libraries(tests_stereo_remap_vk PRIVATE comp_vk_stereo_remap)
endif()
if(TARGET tests_conv_vk_gpu)
	target_sources(tests_conv_vk_gpu PRIVATE conv_fake_provider.c)
	target_include_directories(tests_conv_vk_gpu PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
	target_link_libraries(tests_conv_vk_gpu PRIVATE comp_vk_conv comp_util aux_vk ipc_server_conv ipc_shared displayxr::conversion_runtime aux_os)
	set_target_properties(tests_conv_vk_gpu PROPERTIES CXX_STANDARD 17)
	if(APPLE)
		target_link_libraries(tests_conv_vk_gpu PRIVATE "-framework CoreFoundation" "-framework IOSurface")
		if(XRT_HAVE_METAL)
			# The macOS Metal weave backend's lifted-rect recorder, on a
			# headless Metal device (SKIPs without one).
			target_sources(
				tests_conv_vk_gpu
				PRIVATE conv_metal_weave_rig.m
					${PROJECT_SOURCE_DIR}/src/xrt/compositor/multi/comp_multi_weave_metal_lift.m
				)
			target_include_directories(tests_conv_vk_gpu PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/compositor)
			target_compile_definitions(tests_conv_vk_gpu PRIVATE CONV_TEST_HAVE_METAL_WEAVE)
			target_link_libraries(tests_conv_vk_gpu PRIVATE "-framework Metal" "-framework Foundation")
		endif()
	endif()
endif()
if(TARGET tests_conv_gpu_dedupe)
	target_sources(tests_conv_gpu_dedupe PRIVATE conv_fake_provider.c)
	target_link_libraries(tests_conv_gpu_dedupe PRIVATE comp_d3d11_conv_content displayxr::conversion_runtime d3d11 dxgi)
endif()
if(TARGET tests_lift_dp_golden)
	# The sim_display fake lift + the synthesis it shares with the sim provider,
	# compiled straight in (the plug-in DLL is not linkable). The fake lift
	# reads its knobs through the settings shim (N3c), so that comes along;
	# unbound (no host) it answers from the env aliases, as before.
	target_sources(
		tests_lift_dp_golden
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display/sim_display_lift_d3d11.cpp
			${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display/sim_display_settings.c
			${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_conversion/sim_conv_synth.c
			${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_conversion/sim_conv_synth.cpp
			${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_conversion/sim_conv_fake_ply.c
		)
	target_include_directories(
		tests_lift_dp_golden PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display
					     ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_conversion
		)
	target_link_libraries(tests_lift_dp_golden PRIVATE comp_d3d11_lift aux_os d3d11 dxgi d3dcompiler)
	# #2003: the same conversions core-routed (the v3 adapter over the core).
	if(TARGET ipc_server_conv)
		target_link_libraries(tests_lift_dp_golden PRIVATE ipc_server_conv displayxr::conversion_runtime)
	endif()
	set_target_properties(tests_lift_dp_golden PROPERTIES CXX_STANDARD 17)
endif()
if(TARGET tests_ipc_conv_v4_transports)
	# As tests_lift_dp_golden: the sim_display fake lift compiled straight in, with
	# the settings shim it reads its knobs through (N3c).
	target_sources(
		tests_ipc_conv_v4_transports
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display/sim_display_lift_d3d11.cpp
			${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display/sim_display_settings.c
			${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_conversion/sim_conv_synth.c
			${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_conversion/sim_conv_synth.cpp
			${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_conversion/sim_conv_fake_ply.c
		)
	target_include_directories(
		tests_ipc_conv_v4_transports PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display
						     ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_conversion
		)
	target_link_libraries(
		tests_ipc_conv_v4_transports PRIVATE comp_d3d11_lift ipc_server_conv displayxr::conversion_runtime aux_os
						     d3d11 d3d12 dxgi d3dcompiler
		)
	set_target_properties(tests_ipc_conv_v4_transports PROPERTIES CXX_STANDARD 17)
endif()

if(TARGET tests_oxr_lift_startup)
	# The REAL entry points (oxr_conv.c) and client (ipc_client_lift.c), plus
	# the handle and logger code they verify with, compiled straight in; the
	# wire calls, the lift link and the session bridge under them are faked in
	# tests_oxr_lift_startup_fake.c. Deliberately NOT linked: st_oxr, ipc_client
	# and ipc_shared, whose real definitions of those seams would collide with
	# the fakes. ipc_client is a build dependency only, for its generated
	# headers.
	target_sources(
		tests_oxr_lift_startup
		PRIVATE tests_oxr_lift_startup_fake.c
			tests_oxr_lift_startup_conv_fake.c
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_conv.c
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_conv_gpu_d3d.c
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_handle_base.c
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_logger.c
			${PROJECT_SOURCE_DIR}/src/xrt/ipc/client/ipc_client_lift.c
		)
	target_include_directories(
		tests_oxr_lift_startup
		PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
			$<TARGET_PROPERTY:ipc_client,INTERFACE_INCLUDE_DIRECTORIES>
		)
	target_link_libraries(tests_oxr_lift_startup PRIVATE xrt-interfaces xrt-external-openxr aux_os)
	if(NOT WIN32)
		# The POSIX CPU kind's shared sections (oxr_conv_gpu_d3d.c): no fake,
		# the real ones (they touch no IPC seam the fakes stand in for).
		target_sources(
			tests_oxr_lift_startup PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/ipc/shared/ipc_cpu_buffer.c
			)
		if(APPLE)
			target_link_libraries(tests_oxr_lift_startup PRIVATE "-framework IOSurface" "-framework CoreFoundation")
		endif()
	endif()
	if(TARGET Vulkan::Vulkan)
		# oxr_objects.h pulls in xrt_vulkan_includes.h; st_oxr gets those headers
		# through aux_vk, which this test deliberately does not link (macOS CI has
		# no system vulkan/vulkan.h, Linux does).
		target_link_libraries(tests_oxr_lift_startup PRIVATE Vulkan::Vulkan)
	endif()
	if(XRT_FEATURE_RENDERDOC)
		target_link_libraries(tests_oxr_lift_startup PRIVATE xrt-external-renderdoc)
	endif()
	add_dependencies(tests_oxr_lift_startup ipc_client ipc_shared)
endif()

# ADR-067 -- the service's REAL locate handler over a scripted weave engine. The
# handler is compiled in with the engine calls renamed, so ipc_server's own copy
# and the engines' code are never what the test asks. Needs a service with a weave
# engine: the D3D11 one, or comp_multi's (macOS, desktop Linux).
if(TARGET ipc_server
   AND TARGET comp_multi
   AND NOT ANDROID
   AND NOT MINGW
   AND (XRT_FEATURE_HYBRID_MODE OR NOT WIN32)
	)
	add_executable(
		tests_ipc_weave_window_locate
		tests_ipc_weave_window_locate.cpp tests_ipc_weave_window_locate_fake.c
		tests_ipc_weave_window_locate_fake.h
		${PROJECT_SOURCE_DIR}/src/xrt/ipc/server/ipc_server_handler.c
		)
	if(WIN32)
		set(_engine comp_d3d11_service)
		set(_calls is_d3d11_service weave_idle_released owns_window get_workspace_view_rig get_display_dimensions)
	else()
		set(_engine comp_multi)
		set(_calls)
	endif()
	foreach(_c select enumerate get_published get_metrics get_eyes)
		list(APPEND _calls weave_window_${_c})
	endforeach()
	foreach(_c ${_calls})
		target_compile_definitions(tests_ipc_weave_window_locate PRIVATE ${_engine}_${_c}=wl_${_c})
	endforeach()
	target_compile_definitions(
		tests_ipc_weave_window_locate PRIVATE $<TARGET_PROPERTY:ipc_server,COMPILE_DEFINITIONS>
		)
	target_include_directories(
		tests_ipc_weave_window_locate PRIVATE $<TARGET_PROPERTY:ipc_server,INCLUDE_DIRECTORIES>
		)
	target_link_libraries(tests_ipc_weave_window_locate PRIVATE xrt-external-catch2 xrt-interfaces ipc_server comp_multi)
	add_dependencies(tests_ipc_weave_window_locate ipc_server)
	if(MSVC)
		# As displayxr-service: a machine without Vulkan can run it.
		target_link_options(tests_ipc_weave_window_locate PRIVATE "/DELAYLOAD:vulkan-1.dll")
		target_link_libraries(tests_ipc_weave_window_locate PRIVATE delayimp)
	endif()
	add_test(NAME tests_ipc_weave_window_locate COMMAND tests_ipc_weave_window_locate --success)
	set_tests_properties(tests_ipc_weave_window_locate PROPERTIES ENVIRONMENT "DXR_WEAVE_MULTI_WINDOW=1")
endif()

if(TARGET tests_oxr_weave_window)
	# As tests_oxr_lift_startup: the real entry points compiled in, st_oxr and
	# ipc_client only for their (generated) headers.
	target_sources(
		tests_oxr_weave_window
		PRIVATE tests_oxr_weave_window_fake.c
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_weave.c
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_weave_window.c
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_handle_base.c
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_logger.c
			${PROJECT_SOURCE_DIR}/src/xrt/ipc/client/ipc_client_weave_window.c
		)
	target_include_directories(
		tests_oxr_weave_window
		PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
			$<TARGET_PROPERTY:ipc_client,INTERFACE_INCLUDE_DIRECTORIES>
		)
	target_link_libraries(tests_oxr_weave_window PRIVATE xrt-interfaces xrt-external-openxr aux_os)
	if(TARGET Vulkan::Vulkan)
		target_link_libraries(tests_oxr_weave_window PRIVATE Vulkan::Vulkan)
	endif()
	if(XRT_FEATURE_RENDERDOC)
		target_link_libraries(tests_oxr_weave_window PRIVATE xrt-external-renderdoc)
	endif()
	add_dependencies(tests_oxr_weave_window ipc_client ipc_shared)
endif()

if(TARGET tests_oxr_swapchain_failures)
	# The real swapchain code, compiled straight in: the layout of the oxr_*
	# structs the test builds then matches by construction.
	target_sources(
		tests_oxr_swapchain_failures
		PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_swapchain.c
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_swapchain_vk.c
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_handle_base.c
			${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr/oxr_logger.c
		)
	target_include_directories(
		tests_oxr_swapchain_failures PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr
		)
	target_link_libraries(
		tests_oxr_swapchain_failures PRIVATE xrt-interfaces xrt-external-openxr aux_os aux_util
		)
	if(TARGET Vulkan::Vulkan)
		# oxr_objects.h pulls in xrt_vulkan_includes.h (see tests_oxr_lift_startup).
		target_link_libraries(tests_oxr_swapchain_failures PRIVATE Vulkan::Vulkan)
	endif()
	if(XRT_FEATURE_RENDERDOC)
		target_link_libraries(tests_oxr_swapchain_failures PRIVATE xrt-external-renderdoc)
	endif()
endif()

if(TARGET tests_conv_dp_lift)
	target_sources(tests_conv_dp_lift PRIVATE conv_fake_provider.c)
	target_include_directories(tests_conv_dp_lift PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
	target_link_libraries(tests_conv_dp_lift PRIVATE ipc_server_conv displayxr::conversion_runtime aux_os)
	set_target_properties(tests_conv_dp_lift PROPERTIES CXX_STANDARD 17)
endif()
foreach(_t tests_ipc_conv_v4 tests_lift_v3_shifts)
	if(TARGET ${_t})
		target_sources(${_t} PRIVATE conv_fake_provider.c)
		target_include_directories(${_t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}
		                                          ${PROJECT_SOURCE_DIR}/src/xrt/state_trackers/oxr)
		target_link_libraries(${_t} PRIVATE ipc_server_conv displayxr::conversion_runtime aux_os xrt-external-openxr)
		set_target_properties(${_t} PROPERTIES CXX_STANDARD 17)
	endif()
endforeach()
if(TARGET tests_ipc_conv_cpu)
	target_link_libraries(tests_ipc_conv_cpu PRIVATE ipc_server_conv ipc_shared displayxr::conversion_runtime aux_os)
	set_target_properties(tests_ipc_conv_cpu PROPERTIES CXX_STANDARD 17)
endif()
if(TARGET tests_ipc_lift_core)
	target_sources(tests_ipc_lift_core PRIVATE conv_fake_provider.c)
	target_include_directories(tests_ipc_lift_core PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
	target_link_libraries(tests_ipc_lift_core PRIVATE ipc_server_conv displayxr::conversion_runtime aux_os)
	if(NOT WIN32)
		target_link_libraries(tests_ipc_lift_core PRIVATE ipc_shared) # the CPU I/O glue's buffers
	endif()
	set_target_properties(tests_ipc_lift_core PROPERTIES CXX_STANDARD 17)
endif()

# ADR-042: the sim_display FAKE lift's splat PLY is pinned host-side next to the
# lift mailbox tests (the module that emits it is Windows/D3D11-only).
# ADR-042: the FAKE lift's splat PLY is pinned host-side next to the lift
# mailbox tests. Shared by sim_display's deprecated fake and the
# DisplayXR-SimConversion provider (src/xrt/drivers/sim_conversion/).
target_sources(tests_lift_mailbox PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_conversion/sim_conv_fake_ply.c)
target_include_directories(tests_lift_mailbox PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_conversion)

# ADR-053 P1a: the DisplayXR-SimConversion provider, linked statically through
# its own entry point (sim_conversion_static): no dlopen, no registry, no GPU.
target_link_libraries(tests_sim_conversion PRIVATE sim_conversion_static displayxr::conversion_store)
set_target_properties(tests_sim_conversion PROPERTIES CXX_STANDARD 17)

# ADR-057 S1 + S2: the remote conversion provider (remote_conversion_static)
# against tests/conv_remote_test_server.py, a stdlib-only contract-v1 endpoint
# on 127.0.0.1 started by the test; pack url / auth, the camera-block writer and
# the off-box consent store. Without a Python 3 interpreter the endpoint cases
# SKIP.
target_link_libraries(tests_remote_conversion PRIVATE remote_conversion_static displayxr::conversion_store)
set_target_properties(tests_remote_conversion PROPERTIES CXX_STANDARD 17)
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
	target_compile_definitions(
		tests_remote_conversion PRIVATE "DXR_TEST_PYTHON=\"${Python3_EXECUTABLE}\""
		                                "DXR_TEST_SERVER_PY=\"${CMAKE_CURRENT_SOURCE_DIR}/conv_remote_test_server.py\""
		)
endif()

# ADR-053 P1a: the conversion-provider ABI (xrt_conversion_plugin.h) and the
# conv_* wire family (xrt_conv_wire.h). The ABI test builds as C++17 on purpose
# (the header promises C11 + C++17); the wire test carries a C11 TU so both
# headers also compile as C with every _Static_assert.
target_link_libraries(tests_conversion_abi PRIVATE xrt-interfaces)
set_target_properties(tests_conversion_abi PROPERTIES CXX_STANDARD 17)
target_sources(tests_conv_wire PRIVATE tests_conv_wire_c.c)
target_link_libraries(tests_conv_wire PRIVATE xrt-interfaces)

# ADR-053 P1a (#2000): the conversion core's pure modules - selection,
# readiness state machine + spec-3 mapping, registry + describe cache.
foreach(_conv_test tests_conv_select tests_conv_readiness tests_conv_registry)
	target_link_libraries(${_conv_test} PRIVATE displayxr::conversion_core)
endforeach()

# ADR-053 P4 (#2108): the model store - root order, write protocol over a
# file:// pack, tamper rejection, research-only gating, the store ACL (Windows).
target_link_libraries(tests_conv_store PRIVATE displayxr::conversion_store)
set_target_properties(tests_conv_store PROPERTIES CXX_STANDARD 17)
# XR_DXR_lift spec 6: the GAUSSIANS camera block a lift caller receives and
# the runtime's focus fallback from the splats (provider-agnostic).
target_link_libraries(tests_conv_lift_camera PRIVATE displayxr::conversion_store xrt-external-cjson)
set_target_properties(tests_conv_lift_camera PROPERTIES CXX_STANDARD 17)

# §5.6: locally built models. The fake builder implements the §5.6.2 command
# line; its behaviour is chosen by the variant names the test packs ask for.
if(TARGET tests_conv_model_build)
	add_executable(tests_conv_fake_model_builder conv_fake_model_builder.c)
	target_link_libraries(tests_conv_fake_model_builder PRIVATE aux_util)
	target_link_libraries(
		tests_conv_model_build PRIVATE target_lists displayxr::conversion_store xrt-interfaces aux_os
		)
	target_include_directories(tests_conv_model_build PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/targets/common)
	set_target_properties(tests_conv_model_build PROPERTIES CXX_STANDARD 17)
	target_compile_definitions(
		tests_conv_model_build PRIVATE "FAKE_MODEL_BUILDER=\"$<TARGET_FILE:tests_conv_fake_model_builder>\""
		)
	add_dependencies(tests_conv_model_build tests_conv_fake_model_builder)

	# The CLI end to end (conv_build_cli_e2e.cmake): installers and bulk fetches
	# never build, everywhere; the build itself through the dev override, which
	# an elevated process (the Windows CI runner) never honours -- so that half
	# runs on POSIX only. The pack is written here with the fake builder's bytes.
	if(TARGET cli)
		set(_cb "${CMAKE_CURRENT_BINARY_DIR}/conv_build_cli")
		set(_licence "Test licence: research use only.\n")
		string(REPEAT "dxr-fake-checkpoint\n" 200 _src)
		string(REPEAT "dxr-fake-output:a\n" 100 _out)
		file(WRITE "${_cb}/pack/test.licence.txt" "${_licence}")
		file(WRITE "${_cb}/pack/src/checkpoint.bin" "${_src}")
		string(SHA256 _licence_sha "${_licence}")
		string(SHA256 _src_sha "${_src}")
		string(SHA256 _out_sha "${_out}")
		string(LENGTH "${_src}" _src_len)
		string(LENGTH "${_out}" _out_len)
		set(_src_url "file://${_cb}/pack/src/checkpoint.bin")
		if(WIN32)
			set(_src_url "file:///${_cb}/pack/src/checkpoint.bin")
		endif()
		file(
			WRITE "${_cb}/pack/dxr-test-build.models.json"
			"{ \"schema\": 2, \"pack\": \"dxr-test-build\", \"provider\": \"test\", \"models\": [{\n"
			"  \"name\": \"m-a\", \"version\": \"1.0.0\", \"task\": \"splats-mono\",\n"
			"  \"license\": { \"spdx\": \"LicenseRef-test\", \"commercial\": false },\n"
			"  \"local_build\": { \"script\": \"scripts/export.py\", \"deterministic\": true, \"recipe\": \"fake\",\n"
			"    \"variant\": \"a\", \"tool\": { \"id\": \"fake-model-builder\", \"catalog_id\": \"test-builder\",\n"
			"    \"min_version\": \"1.0.0\", \"signer\": \"first-party\" },\n"
			"    \"sources\": [{ \"role\": \"checkpoint\", \"url\": \"${_src_url}\", \"sha256\": \"${_src_sha}\",\n"
			"      \"size\": ${_src_len}, \"license\": { \"id\": \"test-licence\", \"name\": \"Test licence\",\n"
			"      \"link\": \"https://example.invalid/LICENSE\", \"text\": \"test.licence.txt\",\n"
			"      \"text_sha256\": \"${_licence_sha}\" } }],\n"
			"    \"needs\": { \"ram_mb\": 16, \"disk_mb\": 1 } },\n"
			"  \"variants\": [{ \"id\": \"v\", \"files\": [{ \"role\": \"model\", \"format\": \"bin\",\n"
			"    \"sha256\": \"${_out_sha}\", \"size\": ${_out_len} }] }] }] }\n"
			)
		set(_fake "$<TARGET_FILE:tests_conv_fake_model_builder>")
		if(WIN32)
			set(_fake "")
		endif()
		add_test(
			NAME conv_models_build_cli_e2e
			COMMAND
				${CMAKE_COMMAND} "-DCLI=$<TARGET_FILE:cli>"
				"-DPACK=${_cb}/pack/dxr-test-build.models.json" "-DWORK=${_cb}/work"
				"-DFAKE_BUILDER=${_fake}" "-DFAKE_ENV=DXR_MODEL_BUILDER_FAKE_MODEL_BUILDER" -P
				${CMAKE_CURRENT_SOURCE_DIR}/conv_build_cli_e2e.cmake
			)
		add_dependencies(tests_conv_model_build cli)
	endif()
endif()

# ADR-053 P1a (#2001): the conversion core's runtime half (hosts, lanes,
# pipeline, policy, jobs) against a scriptable CPU fake provider.
target_sources(tests_conv_lanes PRIVATE conv_fake_provider.c)
target_link_libraries(tests_conv_lanes PRIVATE displayxr::conversion_runtime)
# #2030: the still-image dedupe measured against the shipped sim provider.
if(TARGET sim_conversion_static)
	target_link_libraries(tests_conv_lanes PRIVATE sim_conversion_static)
	target_compile_definitions(tests_conv_lanes PRIVATE CONV_LANES_SIM_STATIC)
endif()

# ADR-053 P2 (#2032): the satellite supervisor FSM (pure, scripted clock) and
# the shm command / completion rings with the host wire records.
target_link_libraries(tests_conv_supervisor PRIVATE displayxr::conversion_core)
target_link_libraries(tests_conv_shm_ring PRIVATE displayxr::conversion_core)
if(TARGET tests_conv_os_process)
	add_executable(tests_conv_os_process_helper tests_conv_os_process_helper.c)
	target_link_libraries(tests_conv_os_process_helper PRIVATE aux_os displayxr::conversion_core)
	target_link_libraries(tests_conv_os_process PRIVATE displayxr::conversion_core)
	target_compile_definitions(
		tests_conv_os_process
		PRIVATE "CONV_OS_PROCESS_HELPER=\"$<TARGET_FILE:tests_conv_os_process_helper>\""
		)
	add_dependencies(tests_conv_os_process tests_conv_os_process_helper)
endif()
if(TARGET tests_conv_proxy)
	add_executable(tests_conv_proxy_host tests_conv_proxy_host.c)
	target_link_libraries(tests_conv_proxy_host PRIVATE aux_os aux_util displayxr::conversion_core)
	if(NOT WIN32)
		target_link_libraries(tests_conv_proxy_host PRIVATE xrt-pthreads)
	else()
		target_link_libraries(tests_conv_proxy_host PRIVATE user32)
	endif()
	target_link_libraries(tests_conv_proxy PRIVATE displayxr::conversion_runtime)
	target_compile_definitions(
		tests_conv_proxy PRIVATE "CONV_PROXY_HOST=\"$<TARGET_FILE:tests_conv_proxy_host>\""
		)
	add_dependencies(tests_conv_proxy tests_conv_proxy_host)
	if(WIN32)
		# #2056: the update-flow test drives a real Restart Manager session.
		target_link_libraries(tests_conv_proxy PRIVATE rstrtmgr)
	endif()
	# The real host + the sim provider, compared against the same sources in-service.
	if(TARGET displayxr-conversion-host AND TARGET drv_sim_conversion_plugin AND TARGET sim_conversion_static)
		target_link_libraries(tests_conv_proxy PRIVATE sim_conversion_static)
		if(WIN32 AND TARGET comp_d3d11_lift AND TARGET comp_d3d11_conv_host_lane)
			# The real host over the D3D11 lane on WARP (service glue allocator + lane ops).
			target_link_libraries(
				tests_conv_proxy PRIVATE comp_d3d11_lift comp_d3d11_conv_host_lane d3d11 dxgi
				)
		endif()
		add_dependencies(tests_conv_proxy displayxr-conversion-host drv_sim_conversion_plugin)
		target_compile_definitions(
			tests_conv_proxy
			PRIVATE "CONV_REAL_HOST_EXE=\"$<TARGET_FILE:displayxr-conversion-host>\""
				"SIM_CONVERSION_PATH=\"$<TARGET_FILE:drv_sim_conversion_plugin>\""
			)
	endif()
endif()

# ADR-053 P1a: every XR_DXR_lift v3 sizeof / offsetof / enum pinned, so spec 4
# can only append.
target_link_libraries(tests_lift_abi PRIVATE xrt-external-openxr)

# XR_DXR_lift v3 (ADR-048 Addendum A): the app-rig mapping is checked against the
# shared displayxr-common rig core xrLocateViews runs.
target_link_libraries(tests_aux_lift_rig_depth PRIVATE displayxr::math_core)

# #1855: the webcam eye tracker core (owned by sim_tracking, shared with
# sim_display's deprecated WEBCAM_TRACKING alias) -- geometry, camera-space
# measurement, one-euro, timeout/collapse, device/mode selection, the core
# through its sim_webcam_settings seam, and the worker end to end on the
# synthetic UVC backend with a fake face estimator (no camera is ever opened).
# Always the stub estimator: the default build's contract.
set(_sim_webcam_test_core
	${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_webcam_tracking.c
	${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_webcam_tracker.c
	${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_webcam_source.c
	${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_face_estimator_none.c
	${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_face_yunet.c
	)
target_sources(tests_sim_webcam_tracking PRIVATE ${_sim_webcam_test_core})
target_include_directories(tests_sim_webcam_tracking PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking)
target_link_libraries(tests_sim_webcam_tracking PRIVATE aux_os aux_os_uvc xrt-interfaces)

# sim_tracking SOURCE=webcam through the provider ABI (negotiate / probe /
# describe / start / stop) with a fake host, the synthetic camera and a fake
# estimator injected through the provider's test seam.
target_sources(
	tests_sim_tracking_webcam
	PRIVATE ${_sim_webcam_test_core}
		${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_tracking_plugin.c
		${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_tracking_rig.c
		${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_tracking_script.c
		${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_tracking_webcam.c
	)
target_include_directories(tests_sim_tracking_webcam PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking)
target_link_libraries(tests_sim_tracking_webcam PRIVATE aux_os aux_os_uvc xrt-interfaces)

# sim_tracking SOURCE=rig: the datagram parser and sample rule (pure), and the
# provider end to end through its ABI with a fake host, fed real loopback UDP
# datagrams from the test (no rig, camera or display needed).
target_sources(
	tests_sim_tracking_rig
	PRIVATE ${_sim_webcam_test_core}
		${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_tracking_plugin.c
		${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_tracking_rig.c
		${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_tracking_script.c
		${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking/sim_tracking_webcam.c
	)
target_include_directories(tests_sim_tracking_rig PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_tracking)
target_link_libraries(tests_sim_tracking_rig PRIVATE aux_os aux_os_uvc xrt-interfaces)
if(WIN32)
	target_link_libraries(tests_sim_tracking_webcam PRIVATE ws2_32)
	target_link_libraries(tests_sim_tracking_rig PRIVATE ws2_32)
endif()

# N6 Part 1 (#2144): sim_display's synthetic viewer at a target time — the pure
# half of its get_eye_positions_at slot (sway + square-wave tracking), pinned
# host-side (it compiles into the plug-in).
target_sources(tests_sim_eyes PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display/sim_display_eyes.c)
target_include_directories(tests_sim_eyes PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display)
target_link_libraries(tests_sim_eyes PRIVATE xrt-interfaces)

# ADR-043: the sim_display FAKE stereo camera's scene is pinned host-side next to
# the ring / conversion / disparity-probe tests (it compiles into the plug-in).
target_sources(tests_stereo_camera PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display/sim_display_stereo_camera_pattern.c)
target_include_directories(tests_stereo_camera PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display)

# ADR-043 R2: the rectifier (u_stereo_rectify) against OpenCV-generated golden
# fixtures, and end to end on the sim_display DISTORTED fake (its scene +
# synthetic lens live in the pattern file).
target_sources(tests_stereo_rectify PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display/sim_display_stereo_camera_pattern.c)
target_include_directories(tests_stereo_rectify PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display ${CMAKE_CURRENT_SOURCE_DIR}/fixtures)

# ADR-043 R2: the online vertical-alignment refinement — on the distorted fake
# with an injected, uncalibrated offset + slope, and on one REAL raw frame from
# a Leia SR laptop (fixtures/stereo_vrefine_sr_raw.jpg, decoded with stb_image).
target_sources(tests_stereo_vrefine PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display/sim_display_stereo_camera_pattern.c)
target_include_directories(tests_stereo_vrefine PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/drivers/sim_display ${CMAKE_CURRENT_SOURCE_DIR}/fixtures ${PROJECT_SOURCE_DIR}/src/external/stb)
target_compile_definitions(tests_stereo_vrefine PRIVATE STEREO_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

# ADR-043 Amendment 4: the service's REAL camera manager end to end, driven
# through its IPC handlers with the UVC source on its fake backend (no device,
# no Media Foundation, no service process). Compiles the manager straight in
# rather than linking ipc_server, whose handler file pulls in every compositor;
# the glue stubs the two symbols it would have taken from there.
if(TARGET ipc_server)
	add_executable(
		tests_stereo_camera_manager
		tests_stereo_camera_manager.cpp tests_stereo_camera_manager_glue.c tests_stereo_camera_manager_glue.h
		${PROJECT_SOURCE_DIR}/src/xrt/ipc/server/ipc_server_stereo_camera.c
		${PROJECT_SOURCE_DIR}/src/xrt/ipc/server/ipc_server_peer_creds.c
		)
	target_link_libraries(
		tests_stereo_camera_manager PRIVATE xrt-external-catch2 xrt-interfaces aux_util aux_os aux_os_uvc ipc_shared
		)
	# ipc_server_generated.h (handler prototypes) is generated with ipc_server.
	add_dependencies(tests_stereo_camera_manager ipc_server)
	add_test(NAME tests_stereo_camera_manager COMMAND tests_stereo_camera_manager --success
							 --allow-running-no-tests
		)
	# The off-thread refinement on both map representations, whatever the host's
	# default (the coarse grid on arm64, the per-pixel taps elsewhere): a grid map
	# has no taps, and the worker must still take the RAW samples.
	add_test(NAME tests_stereo_camera_manager_refine_grid COMMAND tests_stereo_camera_manager
								  "[refine_offthread]" --success
		)
	set_tests_properties(tests_stereo_camera_manager_refine_grid PROPERTIES ENVIRONMENT "DXR_STEREO_RECTIFY_GRID=16")
	add_test(NAME tests_stereo_camera_manager_refine_taps COMMAND tests_stereo_camera_manager
								  "[refine_offthread]" --success
		)
	set_tests_properties(tests_stereo_camera_manager_refine_taps PROPERTIES ENVIRONMENT "DXR_STEREO_RECTIFY_GRID=0")
	# #3043: the source remap needs per-pixel taps, so run it on them on every
	# host, and keep the CPU remap covered where taps are the default.
	add_test(NAME tests_stereo_camera_manager_gpu_remap_taps COMMAND tests_stereo_camera_manager "[gpu_remap]"
								       --success
		)
	set_tests_properties(tests_stereo_camera_manager_gpu_remap_taps PROPERTIES ENVIRONMENT "DXR_STEREO_RECTIFY_GRID=0")
	add_test(NAME tests_stereo_camera_manager_cpu_remap COMMAND tests_stereo_camera_manager
								  "manager + UVC fake: RECTIFIED stream converges*" --success
		)
	set_tests_properties(tests_stereo_camera_manager_cpu_remap PROPERTIES ENVIRONMENT "DXR_STEREO_CAMERA_GPU_REMAP=0")
	if(TARGET comp_vk_stereo_remap)
		# The Vulkan rectify path, compiled in as on Android. It needs grid maps.
		# Without a Vulkan device the cases still prove the fall back to the CPU.
		target_link_libraries(tests_stereo_camera_manager PRIVATE comp_vk_stereo_remap)
		target_compile_definitions(tests_stereo_camera_manager PRIVATE XRT_HAVE_STEREO_CAMERA_VK_REMAP)
		add_test(NAME tests_stereo_camera_manager_vk_remap COMMAND tests_stereo_camera_manager "[vk_remap]" --success
									   --allow-running-no-tests
			)
		set_tests_properties(tests_stereo_camera_manager_vk_remap PROPERTIES ENVIRONMENT "DXR_STEREO_RECTIFY_GRID=16")
		# The refinement swaps maps under it: the delivered rows must follow.
		add_test(NAME tests_stereo_camera_manager_vk_remap_refine
			 COMMAND tests_stereo_camera_manager "manager + UVC fake: RECTIFIED stream converges*" --success
			)
		set_tests_properties(
			tests_stereo_camera_manager_vk_remap_refine
			PROPERTIES ENVIRONMENT "DXR_STEREO_RECTIFY_GRID=16;DXR_STEREO_CAMERA_VK_REMAP=1"
			)
	endif()
endif()

# ADR-043 Amendment 4, Windows: the Media Foundation UVC backend's scaled output
# (GPU and CPU video processor) is a plain resize, never letterboxed — through
# the real backend on a generated YUY2 AVI. SKIPs without Media Foundation.
if(WIN32 AND TARGET aux_os_uvc)
	add_executable(tests_uvc_capture_mf tests_uvc_capture_mf.cpp)
	target_link_libraries(tests_uvc_capture_mf PRIVATE xrt-external-catch2 aux_util aux_os aux_os_uvc)
	add_test(NAME tests_uvc_capture_mf COMMAND tests_uvc_capture_mf --success --allow-running-no-tests)
endif()

# ADR-043 Amendment 4, desktop Linux: the V4L2 UVC backend's hardware-free
# parts — enumeration from a fake sysfs/udev tree, format selection, the MJPEG
# decoder (standard-DHT insertion, scale choice, chroma, the built-in decoder;
# libturbojpeg when it loads) and the real backend on a file: MJPEG stream.
# Never opens a camera.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID AND TARGET aux_os_uvc)
	add_executable(tests_uvc_capture_v4l2 tests_uvc_capture_v4l2.cpp)
	target_link_libraries(tests_uvc_capture_v4l2 PRIVATE xrt-external-catch2 aux_util aux_os aux_os_uvc)
	target_include_directories(tests_uvc_capture_v4l2 PRIVATE ${PROJECT_SOURCE_DIR}/src/external/stb)
	add_test(NAME tests_uvc_capture_v4l2 COMMAND tests_uvc_capture_v4l2 --success --allow-running-no-tests)
endif()

# Shared-surface FRAME_TICK coalescing into the controller's input queue
# (macOS + desktop Linux; the queue is pthread-based, so POSIX only). Compiles
# the queue and the comp_multi workspace registry straight into the unit.
if(NOT WIN32 AND NOT ANDROID)
	add_executable(
		tests_ipc_input_queue_frame_tick
		tests_ipc_input_queue_frame_tick.cpp
		${PROJECT_SOURCE_DIR}/src/xrt/ipc/server/ipc_server_input_queue.c
		${PROJECT_SOURCE_DIR}/src/xrt/compositor/multi/comp_multi_workspace.c
		)
	target_include_directories(
		tests_ipc_input_queue_frame_tick PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/ipc
							 ${PROJECT_SOURCE_DIR}/src/xrt/compositor
		)
	target_link_libraries(tests_ipc_input_queue_frame_tick PRIVATE xrt-external-catch2 aux_util aux_os)
	add_test(NAME tests_ipc_input_queue_frame_tick COMMAND tests_ipc_input_queue_frame_tick --success)

	# XR_DXR_workspace_client_input: content-app copies (local UV, pointer
	# owner) and the reserved-key policy of the shared router.
	add_executable(
		tests_ipc_input_route_client
		tests_ipc_input_route_client.cpp
		${PROJECT_SOURCE_DIR}/src/xrt/ipc/server/ipc_server_input_queue.c
		${PROJECT_SOURCE_DIR}/src/xrt/compositor/multi/comp_multi_workspace.c
		)
	target_include_directories(
		tests_ipc_input_route_client PRIVATE ${PROJECT_SOURCE_DIR}/src/xrt/ipc
						     ${PROJECT_SOURCE_DIR}/src/xrt/compositor
		)
	target_link_libraries(tests_ipc_input_route_client PRIVATE xrt-external-catch2 aux_util aux_os)
	add_test(NAME tests_ipc_input_route_client COMMAND tests_ipc_input_route_client --success)
endif()

# #886 -- VK_LAYER_DXR_queue_lock's activation routes through the REAL Vulkan
# loader: the explicit + implicit manifests side by side (as the .deb installs
# them), the enable2 injection unaffected by the implicit twin, the
# DXR_VK_QUEUE_LOCK=1 opt-in for vulkan_enable1 apps, and the route the layer
# reports. Desktop Linux only (the implicit manifest ships there); SKIPs (77)
# without a Vulkan driver.
if(NOT WIN32
   AND NOT ANDROID
   AND NOT APPLE
   AND TARGET VkLayer_DXR_queue_lock
   AND TARGET Vulkan::Vulkan
	)
	add_executable(tests_vk_queue_lock_activation tests_vk_queue_lock_activation.c)
	target_link_libraries(tests_vk_queue_lock_activation PRIVATE Vulkan::Vulkan)
	add_dependencies(tests_vk_queue_lock_activation VkLayer_DXR_queue_lock)
	add_test(NAME tests_vk_queue_lock_activation
		 COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests_vk_queue_lock_activation.sh
			 $<TARGET_FILE:tests_vk_queue_lock_activation>
			 $<TARGET_FILE_DIR:VkLayer_DXR_queue_lock>
		)
	set_tests_properties(tests_vk_queue_lock_activation PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 240)
endif()

# Hermetic plug-in discovery and settings for every POSIX test. Keep this block
# LAST: it walks every test registered above.
#
# On a dev box with a vendor plug-in installed system-wide and a real 3D panel
# attached, a test that reaches plug-in discovery (an instance, a system, the
# CLI, or a spawned tracking / conversion host) would otherwise load the
# INSTALLED plug-in and bind the real panel headless: XRT_PLUGIN_SEARCH_PATH
# only ADDS a directory in front of the per-user and system ones. So each test
# starts from:
#   - XRT_PLUGIN_SEARCH_PATH = a directory holding only this build's
#     sim-display, and DXR_PLUGIN_SEARCH_PATH_ONLY=1 so discovery never looks
#     past the search path (a test's own fixture directory included);
#   - XDG_CONFIG_HOME / XDG_DATA_HOME / XDG_STATE_HOME / XDG_CACHE_HOME under
#     the build tree, so no test reads the user's real DisplayXR settings
#     (preferred plug-in, per-screen display-driver choice, component settings)
#     or writes into them;
#   - DXR_VIEWER_POSE_PAGE=none, so an in-process runtime never attaches to a
#     running service's viewer-pose page (and so never posts tracking demand
#     to it). A test that wants a page names its own.
# These are DEFAULTS, prepended to each test's own ENVIRONMENT (later entries
# win) and overridden by any `cmake -E env` in a test's COMMAND. Windows
# discovery is registry-only and Android has no ctest, so neither is touched.
if(NOT WIN32
   AND NOT ANDROID
   AND TARGET drv_sim_display_plugin
	)
	set(_hermetic_root "${CMAKE_CURRENT_BINARY_DIR}/hermetic")
	set(_hermetic_plugins "${_hermetic_root}/plugins/$<CONFIG>")
	file(GENERATE
	     OUTPUT "${_hermetic_plugins}/200-sim-display.json"
	     CONTENT "{\n  \"file_format_version\": \"1.0\",\n  \"plugin\": {\n    \"id\": \"sim-display\",\n    \"display_name\": \"DXR Sim Display\",\n    \"binary_path\": \"$<TARGET_FILE:drv_sim_display_plugin>\",\n    \"probe_order\": 200\n  }\n}\n"
	     )
	file(MAKE_DIRECTORY "${_hermetic_root}/config" "${_hermetic_root}/data" "${_hermetic_root}/state"
	     "${_hermetic_root}/cache"
	     )
	set(_hermetic_env
	    "XRT_PLUGIN_SEARCH_PATH=${_hermetic_plugins}"
	    "DXR_PLUGIN_SEARCH_PATH_ONLY=1"
	    "XDG_CONFIG_HOME=${_hermetic_root}/config"
	    "XDG_DATA_HOME=${_hermetic_root}/data"
	    "XDG_STATE_HOME=${_hermetic_root}/state"
	    "XDG_CACHE_HOME=${_hermetic_root}/cache"
	    "DXR_VIEWER_POSE_PAGE=none"
	    )
	get_property(_all_tests DIRECTORY PROPERTY TESTS)
	foreach(_t IN LISTS _all_tests)
		set(_t_merged ${_hermetic_env})
		get_test_property(${_t} ENVIRONMENT _t_env)
		if(_t_env)
			list(APPEND _t_merged ${_t_env})
		endif()
		set_tests_properties(${_t} PROPERTIES ENVIRONMENT "${_t_merged}")
	endforeach()
endif()
