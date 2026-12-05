// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Shared runtime/plug-in/display query core for the CLI.
 *
 * One headless discovery pass that fills a self-contained snapshot, plus
 * text + JSON serializers over it. `info` and `selftest` are thin wrappers:
 * they run the query and pick a serializer; the boilerplate that creates an
 * instance, runs vendor plug-in discovery with no compositor, and reads the
 * vendor-neutral display info lives here once. The DXR Dashboard
 * (successor of the #378 Control Panel) and the session-free MCP tools
 * consume the same `--json` shape.
 *
 * @author David Fattal
 */

#pragma once

#include "cli_dims_check.h"

#include "xrt/xrt_plugin.h"
#include "xrt/xrt_component_license.h"
#include "target_plugin_loader.h" // ADR-045 per-plug-in status
#include "os/os_display_desktop.h"
#include "os/os_display_scale.h"
#include "xrt/xrt_device.h"
#include "xrt/xrt_display_zones.h"
#include "xrt/xrt_dp_lift.h"
#include "xrt/xrt_screen.h"
#include "xrt/xrt_display_status.h" // ADR-053 conversion provider rows

#include <stdint.h>
#include <stdbool.h>

typedef struct cJSON cJSON;

/*!
 * Top-level `"schema"` of the CLI's published `--json` shapes (`info`,
 * `displays`, `displays --claims`; ADR-051, display dashboard phase 0). Keys
 * are only ever added; bump this only on an incompatible change.
 */
#define CLI_JSON_SCHEMA 1

struct xrt_instance;
struct xrt_instance_info;
struct xrt_system;
struct xrt_system_devices;
struct xrt_space_overseer;

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Self-test verdict. The integer value is the CLI's exit-code contract for
 * `selftest`, so CI can gate on it: 0 = pass, non-zero = a specific failure.
 */
enum cli_selftest_result
{
	CLI_SELFTEST_PASS = 0,      //!< All checks passed.
	CLI_SELFTEST_INIT_FAIL = 1, //!< Instance / system creation failed.
	CLI_SELFTEST_NO_DP = 2,     //!< No display processor / plug-in discovered.
	CLI_SELFTEST_BAD_INFO = 3,  //!< Plug-in reported invalid display info.
	//! Plug-in's get_local_zone_caps returned a MALFORMED struct (#224 /
	//! ADR-027 P4 probe). NOTE: caps *absence* (legacy plug-in, no D3D11
	//! factory, probe device failure, non-Windows) never fails — only a
	//! present-but-invalid answer does.
	CLI_SELFTEST_BAD_ZONE_CAPS = 4,
	//! An input provider is registered (and not ForceQwerty-overridden)
	//! but did not yield left+right motion-controller role devices with a
	//! valid interaction profile (ADR-034 / #823). NOTE: provider
	//! *absence* never fails — qwerty keeping the hand roles is the
	//! normal no-provider configuration.
	CLI_SELFTEST_BAD_INPUT = 5,
	//! The plug-in's reported panel pixels do NOT match the authoritative
	//! display mode (#1201). The classic cause is a DPI-unaware process
	//! reading virtualised coordinates, but any divergence fails: the whole
	//! point of the check is that `display_dims` must PROVE its number
	//! rather than print it. Absence of an authoritative mode (non-Windows,
	//! monitor unresolvable) never fails.
	CLI_SELFTEST_DIMS_MISMATCH = 6,
	//! This process is not per-monitor DPI aware, so every pixel dimension
	//! it reports came through DPI virtualisation (#1201). Caught even on a
	//! 100%-scaled box, where the numbers happen to come out right and the
	//! dims check above therefore cannot see the regression. Windows-only.
	CLI_SELFTEST_NOT_DPI_AWARE = 7,
	//! A better-ranked plug-in was present at discovery and failed to load,
	//! so the runtime silently fell back to a worse one — in practice the
	//! vendor-neutral sim_display (#1212). Absence of a better-ranked
	//! candidate never fails, so hardware-free dev boxes and CI stay green;
	//! what fails is the case where a vendor plug-in WAS there and got
	//! rejected (the classic being an ABI-rotted hand-built plug-in), which
	//! previously reported PASS over a black screen.
	CLI_SELFTEST_VENDOR_DP_REJECTED = 8,

	/*!
	 * Another OpenXR runtime holds `ActiveRuntime`, so apps on this box
	 * reach IT and never reach DisplayXR — however healthy everything the
	 * other checks probe happens to be.
	 *
	 * ABSENCE NEVER FAILS: an UNSET key is a PASS, which keeps CI and
	 * from-source dev boxes (no installed runtime, no key) green. Only a
	 * key that is set and points somewhere that is not this DisplayXR
	 * install fails. Without this check the self-test reported a clean
	 * sweep on a box where every app was silently loading a competing
	 * runtime, which is exactly the report that sent someone hunting
	 * through the compositor for a fault that was one registry value.
	 */
	CLI_SELFTEST_RUNTIME_HIJACKED = 9,

	/*!
	 * A provider supplied a `XRT_DEVICE_TYPE_NAVIGATION` device (ADR-034
	 * Amendment 4 / #1380) and the rig role did not actually work: the role
	 * did not land on it, or the head's pose — which IS the composed rig —
	 * never moved, or went non-finite, or a scripted recenter never brought
	 * it back.
	 *
	 * ABSENCE NEVER FAILS, same rule as the input-provider check above: a
	 * system with no navigation device is not "no rig", it is the runtime's
	 * own fly camera holding it, which is the state of every box without a
	 * navigating provider.
	 */
	CLI_SELFTEST_BAD_RIG = 10,
	/*!
	 * The plug-in's 2D→3D conversion module (XR_DXR_lift, ADR-042) answered
	 * a MALFORMED caps struct (unknown mode bits, a state out of range, a
	 * READY module with no streams, an NVIEW module with < 2 views). ABSENCE
	 * NEVER FAILS: no module (modes 0) — the state of every plug-in without
	 * one, and of sim_display — passes.
	 */
	CLI_SELFTEST_BAD_LIFT_CAPS = 11,

	/*!
	 * The active plug-in fills the stereo camera slots (ADR-043) and one of
	 * its cameras is described out of contract: zero / odd eye extent, an
	 * unknown native format, a non-positive frame rate, or CALIBRATED with no
	 * (or a degenerate) calibration. ABSENCE NEVER FAILS: no slots or zero
	 * cameras is the state of almost every box.
	 */
	CLI_SELFTEST_BAD_STEREO_CAMERA = 12,

	/*!
	 * A registered conversion provider (ADR-053) described a MALFORMED
	 * capability: unknown task, lanes 0 / unknown lane bit, min_views >
	 * max_views or > 8, VIEWS_* without EXPLICIT_VIEWPOINTS, an unknown
	 * licence class, a duplicate / zero cap_id, a failing describe_cap, or a
	 * get_state answer out of range (spec §7.2). ABSENCE NEVER FAILS: no
	 * provider registered, a provider that declines its probe, or one the
	 * loader rejects (ABI, missing binary) all pass — they are reported, not
	 * failed. The check enumerates, negotiates, probes and describes; it never
	 * warms (no model load).
	 */
	CLI_SELFTEST_BAD_CONVERSION = 13,
};

//! Hardware adapters reported by the GPU-topology probe (#918).
#define CLI_MAX_GPU_ADAPTERS 8

//! Room for every allow-listed name in @ref u_setting (#1252), with headroom.
#define CLI_MAX_SETTINGS 32

/*!
 * One allow-listed performance setting, resolved exactly as a process starting
 * now would resolve it (#1252).
 */
struct cli_setting_row
{
	char name[64];
	char value[128]; //!< Empty when nothing set it.
	bool set;
	//! "env" / "user" / "machine" / "default" — see @ref u_setting_source_str.
	char source[16];
};

/*!
 * One hardware DXGI adapter, as reported by the #918 GPU-topology probe.
 * Software adapters (WARP / Basic Render Driver) are skipped.
 */
struct cli_gpu_adapter
{
	char name[128];
	//! Packed exactly as Vulkan reports `VkPhysicalDeviceIDProperties::deviceLUID`
	//! (raw LUID bytes, LowPart first) — the same packing
	//! @ref d3d_scanout_adapter_luid returns.
	uint64_t luid;
	uint64_t dedicated_vram_bytes;
	uint32_t vendor_id; //!< PCI vendor id (DXGI_ADAPTER_DESC1::VendorId)
	uint32_t device_id; //!< PCI device id
	//! The user-mode driver version, "a.b.c.d" (IDXGIAdapter::CheckInterfaceSupport); "" when unknown.
	char driver_version[32];
};

/*!
 * A fully self-contained snapshot of runtime / plug-in / display state.
 * All pointers from the runtime are copied into fixed buffers and the
 * instance is destroyed before @ref cli_query_run returns, so the result
 * stays valid with no dangling iface pointers and no live runtime objects.
 */
//! = XRT_SYSTEM_MAX_DEVICES, without pulling xrt_system.h into every CLI TU (N7 device list).
#define CLI_INPUT_MAX_DEVICES 32

//! Registered providers per class whose licence state `info` / `selftest` carry (ADR-054 N5).
#define CLI_QUERY_MAX_LICENSES 16

//! One registered component's licence state, by registration id.
struct cli_query_license
{
	char id[64];
	struct xrt_component_license_state license;
};

struct cli_query_result
{
	/* Runtime. */
	char runtime_description[256];
	//! "X.Y.Z" -- xrGetInstanceProperties' runtimeVersion (#1790).
	char version[32];
	char git_tag[128];
	uint32_t plugin_abi_version; //!< XRT_PLUGIN_API_VERSION_CURRENT.

	/* Windows `ActiveRuntime`. `queried` is false on non-Windows. */
	bool active_runtime_queried;
	bool active_runtime_set;
	char active_runtime[1024];
	//! False only when the key is SET and points away from this install.
	bool active_runtime_ok;
	//! Human verdict for the `active_runtime` self-test check.
	char active_runtime_note[512];

	/* Per-stage outcomes (mirror the self-test checks). */
	bool instance_ok;
	bool system_ok;
	bool head_ok;
	bool plugin_ok;
	bool display_info_ok;
	bool dims_ok;
	enum cli_selftest_result result_code;

	/* Active vendor plug-in identity (valid iff plugin_ok). */
	char plugin_id[64];
	char plugin_name[128];
	char plugin_vendor[64];
	char plugin_version[64];

	/* Discovery outcome (#1212). `vendor_dp_ok` is false only when a
	 * BETTER-RANKED plug-in than the active one was attempted and failed —
	 * i.e. the runtime fell back. Absence of such a candidate is fine. */
	bool vendor_dp_ok;
	char vendor_dp_note[256];
	/* N3b: better-ranked plug-ins discovery skipped because they are
	 * DISABLED (`Enabled` = 0 / `"enabled": false`), incl. a disabled
	 * PreferredPlugin. Never a failure — the user asked — but the
	 * `display_processor` block says so (`skipped_disabled`). */
	int skipped_disabled_count;
	char skipped_disabled[8][64];
	//! Registration id of the winning row ("" when none) — `plugin_id` is
	//! iface->id, which two rows of one DLL share.
	char active_row_id[64];

	/* ADR-045 — every registered plug-in with its load outcome and the
	 * platform state + hint it reports (UNKNOWN for a plug-in that predates
	 * the get_platform_state slot). Sorted by ProbeOrder. Valid once the
	 * instance was created; count 0 otherwise. */
	int plugin_state_count;
	struct target_plugin_status plugin_states[16];

	/* Head/display device description (valid iff head_ok). */
	char head_str[256];

	/* Rendering-mode snapshot incl. per-mode tracking flags (#441;
	 * valid iff head_ok — count 0 if the device exposes none). */
	uint32_t rendering_mode_count;
	struct xrt_rendering_mode rendering_modes[XRT_MAX_RENDERING_MODES];

	/* Vendor-neutral display info (valid iff display_info_ok). */
	struct xrt_plugin_display_info display_info;

	/* #1301 — the panel monitor's FULL desktop rect + stable device name,
	 * resolved from `display_info.display_screen_left/top` exactly the way
	 * the runtime resolves it for `XR_DXR_display_info`. Lets `info` show
	 * what an app would be told about where to put its window, and whether
	 * that is a real panel or a primary-monitor fallback.
	 * Valid iff desktop_info_ok. */
	struct os_display_desktop_info desktop_info;
	bool desktop_info_ok;
	/* Which rule picked that monitor (origin / size match / physical-size
	 * match / primary fallback) and how ambiguous the choice was. A rect
	 * deduced from a size match and one read off a reported origin are very
	 * different evidence, and a bug report has to be able to tell them
	 * apart. */
	struct os_display_panel_match desktop_match;
	/* True when the resolved monitor's mode equals the plug-in's reported
	 * native panel resolution — i.e. we really did land on the 3D panel. */
	bool desktop_info_is_panel;

	/* X11 window-placement granularity (XWayland global scale). Every RandR
	 * output's X11 size against its DRM connector mode; answers "3D stutters
	 * when I drag" without log forensics. Valid iff x11_scale_ok (Linux
	 * desktop with an X server reachable). */
	struct os_display_scale_report x11_scale;
	bool x11_scale_ok;

	/* #1201 — the authoritative panel mode, so `display_dims` can PROVE the
	 * plug-in's `display_pixel_*` instead of printing it. Windows-only:
	 * `EnumDisplaySettingsW(ENUM_CURRENT_SETTINGS)` on the monitor the
	 * plug-in points at (`display_screen_left/top`, else the primary),
	 * which returns TRUE pixels regardless of this process's DPI awareness
	 * — that is exactly what makes it a usable oracle for a bug whose whole
	 * signature is DPI-virtualised coordinates.
	 *
	 * native_probed — a mode was read (false ⟹ non-Windows, or the monitor
	 *                 could not be resolved; NEVER a failure).
	 * dims_verdict  — the comparison (@ref cli_dims_compare); MISMATCH is
	 *                 the only value that fails, as DIMS_MISMATCH.
	 * dims_note     — human-readable outcome, reused by both serializers. */
	bool native_probed;
	uint32_t native_pixel_width;
	uint32_t native_pixel_height;
	uint32_t native_refresh_hz;
	char native_device[40]; //!< GDI device name, e.g. DISPLAY1.
	enum cli_dims_verdict dims_verdict;
	char dims_note[224];

	/* #1201 — this process's own DPI awareness, so the tool's output says
	 * whether it is entitled to be believed. Windows-only ("n/a" elsewhere).
	 * A tool that reports the panel MUST report this too: it is the single
	 * fact that separates "the panel is 2560x1440" from "I am not allowed to
	 * see that the panel is 3840x2160". */
	char dpi_awareness[32];
	//! False only on Windows, and only when the process is NOT per-monitor
	//! aware. Non-Windows leaves it true — awareness is a Windows concept.
	bool dpi_aware_ok;

	/* #224 / ADR-027 P4 zone-caps probe (Windows-only: WARP D3D11 device +
	 * the plug-in's create_dp_d3d11 + get_local_zone_caps, headless).
	 * probed   — the DP answered the caps query (false ⟹ legacy plug-in /
	 *            no D3D11 factory / probe device failure / non-Windows;
	 *            never a failure).
	 * malformed — the answer violated the contract (supported > 1, a
	 *            supported DP with a zero grid, wish_fractional > 1,
	 *            switch_granularity out of range) ⟹ BAD_ZONE_CAPS.
	 * note     — human-readable probe outcome for the serializers. */
	bool zone_caps_probed;
	bool zone_caps_malformed;
	char zone_probe_note[128];

	/* Stereo camera slots (ADR-043, `stereo_camera_caps`). Absence never
	 * fails; only an out-of-contract camera description does. */
	uint32_t stereo_camera_count;
	bool stereo_camera_malformed;
	char stereo_camera_note[200];
	struct xrt_dp_local_zone_caps zone_caps;

	/* ADR-042 lift-caps probe (Windows-only: WARP D3D11 device + the plug-in's
	 * lift-only DP factory, else its ordinary one with a NULL window, then
	 * lift_get_caps). Same outcome contract as the zone probe: modes 0 / no
	 * slots / no factory pass; only a malformed answer fails. */
	bool lift_caps_probed;
	bool lift_caps_malformed;
	char lift_probe_note[160];
	struct xrt_dp_lift_caps lift_caps;

	/* ADR-053 `conversion_providers` check (#2006): enumerate -> negotiate ->
	 * probe -> describe (target_conv_status), NO model load. Absence never
	 * fails; only a malformed descriptor does (CLI_SELFTEST_BAD_CONVERSION).
	 * `conv_count` is the provider rows (registered providers + the static
	 * dp-lift row when the active plug-in has the lift-only factory). */
	bool conv_evaluated;
	uint32_t conv_count;
	uint32_t conv_registered;
	uint32_t conv_negotiated;
	uint32_t conv_malformed_rows;
	uint32_t conv_bad_descriptors;
	uint32_t conv_task_count;
	bool conv_dp_lift_declared;
	char conv_kill_switch[16]; //!< #2029: "DXR_CONV" / "DXR_LIFT" when that switch emptied the pass
	char conv_note[256];
	struct xrt_status_conv_provider conv_providers[XRT_STATUS_MAX_CONV_PROVIDERS];

	/* Input-provider checks (ADR-034 / #823). Absence never fails: with
	 * no provider registered — or the ForceQwerty override set, or the
	 * provider's hardware simply not plugged in — the fields stay "not
	 * evaluated" and the verdict is untouched. Only a registered,
	 * non-overridden provider whose hardware IS present and which then
	 * fails to produce left+right motion-controller role devices (valid
	 * `xrt_device_name` interaction profile) flips the verdict to
	 * BAD_INPUT.
	 *
	 * "Provider registered but its hardware is absent" is the normal
	 * state of any box whose tracker is unplugged, and it is a PASS: the
	 * arbiter hands the hand roles to qwerty, which is exactly right. */
	/* ADR-054 N5: every registered provider's licence state, as its binary
	 * reports it (negotiate only). Data: an unlicensed provider is skipped by
	 * selection and never fails the self-test. */
	int input_license_count;
	struct cli_query_license input_licenses[CLI_QUERY_MAX_LICENSES];
	int tracking_license_count;
	struct cli_query_license tracking_licenses[CLI_QUERY_MAX_LICENSES];

	int input_provider_count;    //!< registered providers (enumerated, unloaded)
	int input_enabled_count;     //!< ...of which Enabled (ADR-054 N4: Enabled=0 must fall back)
	int input_scan_declined;     //!< loader scan: providers that declined cleanly
	int input_scan_failed;       //!< loader scan: providers that could not be dispatched (load / ABI)
	int input_scan_untrusted;    //!< loader scan: providers the provenance gate refused (ADR-054 N4b)
	bool input_force_qwerty;     //!< ForceQwerty override set

	/* ADR-054 N7 (#2143): the EmulatedControllers gate as read by the loader
	 * (value + where it came from: user | machine | file | default), and the
	 * system's device list as data so a conformance cell can assert the
	 * qwerty pair's presence / absence from a field, not log text. */
	int input_emulated_controllers; //!< 1 = the qwerty pair is published (default), 0 = withheld
	char input_emulated_source[12];
	int input_device_count;
	char input_device_str[CLI_INPUT_MAX_DEVICES][64];
	int input_device_type[CLI_INPUT_MAX_DEVICES]; //!< enum xrt_device_type

	bool input_provider_active;  //!< a provider claimed the system
	bool input_provider_present; //!< …and its hardware is there right now
	bool input_evaluated;        //!< checks ran (provider present, no override)
	bool input_left_ok;
	bool input_right_ok;
	char input_provider_id[64];
	/* N3b: the resident providers' REGISTRATION ids in priority order
	 * (index 0 = the one the loader ranked first — the PreferredPlugin row
	 * when one is set). `input_provider_id` above is iface->id, which two
	 * rows of one DLL share; this is what tells them apart. */
	int input_ranked_count;
	char input_ranked[16][64];
	char input_left_str[256];
	char input_right_str[256];
	char input_note[256];
	/* Ultraleap's implicit OpenXR layer (XR_APILAYER_ULTRALEAP_hand_tracking)
	 * is registered + enabled while an `ultraleap` input provider is
	 * registered: the layer resets the Leap to Head-mounted mode in every
	 * OpenXR app. A WARNING only, never a selftest failure. */
	bool input_ultraleap_layer_warn;
	char input_ultraleap_layer_note[1024];

	/* ADR-054 N6 Part 2: the viewer-tracking class — the scan tally, the
	 * resident rows in rank order, and the primary screen's viewer source as
	 * the trunk would arbitrate it (evaluated headlessly: nothing started). */
	bool tracking_evaluated;     //!< the arbitration ran (display info known)
	int tracking_registered;     //!< usable rows
	int tracking_enabled;        //!< ... of which enabled
	int tracking_scan_declined;  //!< enabled, dispatched, no usable source
	int tracking_scan_failed;    //!< load / ABI failures
	int tracking_scan_untrusted; //!< refused by the provenance gate
	int tracking_ranked_count;
	char tracking_ranked[16][64];
	char tracking_viewer_source[96]; //!< "dp" / "provider:<id>" / "nominal"
	char tracking_viewer_reason[128];
	char tracking_viewer_policy[16];  //!< the DP's viewer policy: OWN / EXTERNAL_OK / FIXED
	uint32_t tracking_composed_modes; //!< what XR_DXR_display_info would advertise (composed)

	/* Rig (navigation) role checks (ADR-034 Amendment 4 / #1380). ABSENCE
	 * NEVER FAILS: with no `XRT_DEVICE_TYPE_NAVIGATION` device in the
	 * system the fields stay "not evaluated" and the verdict is untouched —
	 * the qwerty fly camera holding the rig is the normal configuration.
	 *
	 * When one IS present the check drives the role END TO END, which is
	 * the point: the role landing on the device proves the arbiter walk,
	 * and the HEAD's pose moving proves the composer actually took the
	 * provider's navigation frame as the rig source. A green role with a
	 * frozen head is exactly the regression a role-only assertion misses.
	 *
	 * `rig_recenter_expected` is derived from the DEVICE, not from an env
	 * knob: the scripted provider's RECENTER timestamp is watched across
	 * the sample window, and only if it advances at least twice is a return
	 * to `rig_initial` something the run is entitled to demand. A real
	 * provider recenters on user intent, which a headless self-test cannot
	 * provoke, so it stays unexpected and passes. */
	bool rig_nav_present;       //!< a NAVIGATION device is in xsysd->xdevs
	bool rig_evaluated;         //!< checks ran (a navigation device exists)
	bool rig_role_ok;           //!< xrt_system_roles::rig points at that device
	bool rig_moves_ok;          //!< head moved (or head and provider both at rest) and stayed finite
	bool rig_recenter_expected; //!< >= 2 scripted recenters fired during the window
	bool rig_recenter_ok;       //!< …and the head returned to one identical pose each time
	uint32_t rig_recenter_seen; //!< recenter timestamp advances observed
	uint32_t rig_repeat_max;    //!< largest exact-repeat count among the sampled head poses
	float rig_travel_m;         //!< furthest the head got from its first sample
	float rig_nav_travel_m;     //!< furthest the navigation device's own pose got from its first sample
	bool rig_at_rest;           //!< head AND provider both still: no navigation input, composition not exercised
	char rig_nav_str[256];
	char rig_note[224];

	/* Hand-tracking role checks (#825 Tier 2), same absence-never-fails
	 * rule: `expected` = a provider role device advertises
	 * `supported.hand_tracking`; only expected-but-unfilled static
	 * hand-tracking roles flip the verdict to BAD_INPUT. A provider whose
	 * devices carry no hand-tracking inputs (net_input feeder) leaves all
	 * four fields false and passes. */
	bool input_ht_expected_left;
	bool input_ht_expected_right;
	bool input_ht_left_ok;
	bool input_ht_right_ok;

	/* DP-factory selection divergence probe. Two render paths choose the
	 * display processor differently: the in-process D3D11/D3D12/VK/Metal path
	 * reads the scalar dp_factory (== the active plug-in, `plugin_id` above),
	 * while the D3D11 service / shell path AND in-process GL read the
	 * per-monitor DP registry's PRIMARY entry (`comp_dp_factory_for_window`
	 * with COMP_DP_PRIMARY_MONITOR → xrt_dp_registry_primary_entry). On a single display they MUST
	 * agree — the loader enforces it for any monitor the active plug-in claims
	 * (#1521) — and a mismatch means standalone apps, GL apps and the shell
	 * weave with different DPs — e.g. Leia in-process but sim_display in the
	 * shell, which silently drops shell head-tracking. Reproduced headlessly
	 * here: the CLI runs in-process, so it computes BOTH selections with no
	 * service running.
	 * probed   — the probe ran (registry resolution executed).
	 * mismatch — in-process plug-in id != service (registry primary) plug-in id. */
	bool dp_sel_probed;
	bool dp_sel_mismatch;
	uint32_t dp_sel_monitor_count; //!< EDID monitors enumerated.
	uint32_t dp_sel_claim_count;   //!< registry entries (monitors a plug-in claimed).
	char dp_sel_inproc_id[64];     //!< in-process path plug-in id (mirrors plugin_id).
	char dp_sel_service_id[64];    //!< service path plug-in id (registry primary; == in-proc on empty registry).
	char dp_sel_service_conf[24];  //!< service claim confidence label (FALLBACK/EDID/VERIFIED/scalar-fallback).

	/* Multi-screen M1 — the per-screen list `xrEnumerateDisplaysDXR` reports,
	 * built from the same registry + display info the runtime uses
	 * (target_screens_build), so M1 is verifiable without a window.
	 * screens_probed — the list was built (the active plug-in described its
	 * panel; an empty registry still yields the synthesized default). */
	bool screens_probed;
	struct xrt_screen_list screens;

	/* #918 GPU topology — does this box pay a cross-adapter present to get
	 * the woven frame onto the panel? Windows-only: `gpu_probed` stays false
	 * everywhere else and the serializers print nothing but an "n/a" line.
	 *
	 * scanout — the adapter that owns the output the panel is scanned out
	 *           on (`d3d_scanout_adapter_luid` over the plug-in's panel
	 *           rect). Unresolvable is reported as such, never guessed.
	 * render  — the adapter the runtime would suggest by default, i.e. the
	 *           hardware adapter with the MOST dedicated VRAM (mirrors the
	 *           dGPU classification in oxr_d3d.cpp; deliberately not
	 *           EnumAdapterByGpuPreference, which a per-app
	 *           UserGpuPreferences entry can reorder).
	 * applies — render != scanout, i.e. the session pays the cross-adapter
	 *           present unless the split moves the weave. Since #918 Phase 3
	 *           the split is ON by default, so `applies` is now "the split has
	 *           something to do here", not "the flag would have something to
	 *           move if it were set". */
	bool gpu_probed;
	uint32_t gpu_adapter_count;
	struct cli_gpu_adapter gpu_adapters[CLI_MAX_GPU_ADAPTERS];
	bool gpu_scanout_resolved;
	uint64_t gpu_scanout_luid;
	char gpu_scanout_name[128];
	bool gpu_render_resolved;
	uint64_t gpu_render_luid;
	char gpu_render_name[128];
	bool gpu_split_applies;
	char gpu_verdict[192]; //!< the one-line verdict, reused verbatim by selftest.
	bool gpu_weave_env_set;
	//! DXR_WEAVE_ON_SCANOUT value when set. Since #918 Phase 3 this is a KILL
	//! SWITCH, not an opt-in — unset means the split is allowed. Since #1252 it
	//! is resolved through the settings chain, not `getenv` alone, so it agrees
	//! with what the runtime will actually do; `gpu_weave_source` says where it
	//! came from.
	char gpu_weave_env[64];
	char gpu_weave_source[16]; //!< "env" / "user" / "machine" / "default".
	/*!
	 * #2317 step 2: DXR_HUB as THIS process resolves it (the settings chain;
	 * a managed name). The in-process D3D11 leg weaves through the D3D11 hub by
	 * default on a cross-adapter box; `DXR_HUB=0` is the kill switch and `=1`
	 * also engages it on one adapter. An "env" source says nothing about another
	 * process, "user" / "machine" describe every app; either way a hint — the
	 * session's own `hub placement:` log line is the truth.
	 */
	bool gpu_hub_env_set;
	char gpu_hub_env[64];
	char gpu_hub_source[16]; //!< "env" / "user" / "machine" / "default".
	/*!
	 * #2375: DXR_SPLIT_D3D12_HYBRID_REROUTE as THIS process resolves it (the
	 * settings chain; a managed name). An in-process D3D12 session on a
	 * cross-adapter box weaves through the D3D11 hub by default; `=0` is the
	 * kill switch back to the tier's own-legs split. A hint, like the DXR_HUB
	 * fields: the session's `hub placement:` log line is the truth.
	 */
	bool gpu_d3d12_reroute_env_set;
	char gpu_d3d12_reroute_env[64];
	char gpu_d3d12_reroute_source[16]; //!< "env" / "user" / "machine" / "default".
	/*!
	 * #918 Phase 2b — the SERVICE split, as far as a headless tool can honestly
	 * answer it: this process is not the service, holds no IPC connection, and
	 * must not pretend to know what the running service decided. What it does
	 * know is the two inputs — the topology verdict above and the flag — and
	 * that the service's Stage A takes exactly those. So this is a WOULD-ENGAGE
	 * statement, and it says so.
	 */
	char gpu_service_split[160];
	//! DXR_SPLIT_INGRESS as set, or the default the service would pick.
	char gpu_split_ingress[32];
	/*!
	 * ADR-037 §7 / #1153 — the adapter the service creates its INGEST device
	 * on, i.e. the adapter clients' shared textures must land on. Resolved by
	 * the same `d3d_render_adapter` unit the service itself calls, so
	 * `DXR_D3D_FORCE_GPU` shows up here exactly as the service would honour it
	 * (which is the point: the override arm has to be checkable before the
	 * service is started). Distinct from `gpu_render_*` above, which is the
	 * unforced "most dedicated VRAM" default suggestion.
	 */
	bool gpu_ingest_resolved;
	uint64_t gpu_ingest_luid;
	char gpu_ingest_name[128];
	char gpu_ingest_provenance[64]; //!< which rule decided ("most VRAM", "env-forced: scanout", …).
	char gpu_service_ingest[224];   //!< the composed one-liner both serializers print.
	char gpu_note[128];             //!< why the probe could not answer, when it could not.

	/*!
	 * #1252 — the allow-listed performance settings, resolved through the same
	 * chain (env > per-user file > machine default) the runtime itself uses, so
	 * this report says what a process starting now would actually get rather
	 * than only what this process's environment holds.
	 *
	 * A row whose `source` is `"env"` came from THIS process's environment and
	 * says nothing about any other process; `"user"` / `"machine"` / `"default"`
	 * are machine-wide and do describe what another app will see. The Control
	 * Panel renders that distinction rather than flattening it.
	 */
	uint32_t setting_count;
	struct cli_setting_row settings[CLI_MAX_SETTINGS];
	char settings_user_file[512];   //!< Path of the per-user store (may not exist).
	char settings_user_written[32]; //!< ISO date it was last written, or empty.

	/*!
	 * #1234 / #902 — is `VK_LAYER_DXR_queue_lock` reachable by the Vulkan
	 * loader? INFORMATIONAL ONLY. Probed on Windows (the ExplicitLayers
	 * registry key) and desktop Linux (the loader's explicit_layer.d search
	 * path, #2036); `vk_layer_probed` stays false elsewhere. On Linux
	 * "registered" means a manifest was found and `enabled` is always true.
	 *
	 * The layer is what lets the #868 late-weave repaint share the app's
	 * VkQueue on a GPU whose graphics family exposes a single queue. Without
	 * it the compositor falls to tier 3 — pacing only, no repaint — and says
	 * so once, in an app log nobody aggregates. Selftest is headless, so it
	 * can never observe the tier decision itself (that happens at compositor
	 * create, on a real device); what it CAN do is answer whether the input
	 * the tier decision depends on is intact on this box.
	 *
	 * This is a REPORTING field. It never changes tier selection, and it must
	 * never fail the run: a from-source build has no registration at all (the
	 * installer writes it, `build_windows.bat` does not), and CI's selftest
	 * gate registers only the sim-display plug-in — so a fatal check here
	 * would fail the very gate it is meant to protect.
	 *
	 * registered  — an `ExplicitLayers` value names our manifest.
	 * enabled     — …and its DWORD data is 0 (non-zero disables it).
	 * manifest_ok — the named .json exists and parses.
	 * library_ok  — its `library_path` resolves to a file that exists.
	 *               "Relative" is NOT the broken shape — the loader joins
	 *               library_path to the manifest's directory whenever it
	 *               contains the platform directory symbol, a BACKSLASH on
	 *               Windows. So ".\\x.dll" is fine and is what the package
	 *               ships. What breaks is a path with NO separator ("x.dll",
	 *               or "./x.dll", whose slash is not the Windows symbol):
	 *               that goes to LoadLibraryEx verbatim, fails with error 87,
	 *               and reaches the app as VK_ERROR_OUT_OF_HOST_MEMORY naming
	 *               neither the layer nor the path. Measured note:
	 *               src/xrt/targets/vk_layer/CMakeLists.txt.
	 * note        — the one-line verdict, reused verbatim by selftest.
	 */
	bool vk_layer_probed;
	bool vk_layer_registered;
	bool vk_layer_enabled;
	bool vk_layer_manifest_ok;
	bool vk_layer_library_ok;
	char vk_layer_manifest[512];
	char vk_layer_library[512];
	char vk_layer_note[256];

	/*!
	 * #886 — the IMPLICIT twin of the manifest above (desktop Linux only):
	 * the same layer for vulkan_enable1 apps, loaded only when the app's
	 * environment has DXR_VK_QUEUE_LOCK=1. INFORMATIONAL ONLY, like the
	 * explicit probe. `gated` is the safety property: an implicit manifest
	 * without that enable_environment would load the layer into every Vulkan
	 * process on the box.
	 */
	bool vk_ilayer_probed;
	bool vk_ilayer_gated;
	bool vk_ilayer_library_ok;
	char vk_ilayer_manifest[512];
	char vk_ilayer_library[512];
	char vk_ilayer_note[256];
};

/*!
 * Live runtime objects created by @ref cli_query_fill, kept so the caller
 * decides when (or whether) to tear them down. The Android diag bridge
 * skips teardown entirely — its short-lived process exits instead, because
 * vendor plug-in destroy can hang (displayxr-leia-plugin#39).
 */
struct cli_query_handles
{
	struct xrt_instance *xi;
	struct xrt_system *xsys;
	struct xrt_system_devices *xsysd;
	struct xrt_space_overseer *xso;
};

/*!
 * Run the headless discovery pass and fill @p out. Creates an instance and
 * system devices with NO compositor, runs the real plug-in discovery path,
 * reads display info, then tears everything down. Emits nothing to stdout
 * (so `--json` output stays clean). Always safe to call; failures are
 * recorded in the per-stage booleans and @ref cli_query_result::result_code.
 */
void
cli_query_run(struct cli_query_result *out);

/*!
 * As @ref cli_query_run but leaves the runtime objects alive in @p h; pair
 * with @ref cli_query_teardown. The snapshot in @p out is self-contained
 * either way (no pointers into the live objects). @p ii is optional (NULL
 * on desktop); Android callers must pass one carrying vm + context —
 * android_instance_base_init dereferences it.
 */
void
cli_query_fill(struct cli_query_result *out, struct cli_query_handles *h, const struct xrt_instance_info *ii);

void
cli_query_teardown(struct cli_query_handles *h);

/* Serializers — info dump (all fields) and self-test (per-check verdict). */

/* cJSON tree builders (caller owns the returned object); the print_*_json
 * functions are thin printf wrappers over these. */
cJSON *
cli_query_info_to_cjson(const struct cli_query_result *r);

cJSON *
cli_query_selftest_to_cjson(const struct cli_query_result *r);

/*!
 * The XR_DXR_lift (ADR-042) caps contract: true when @p caps is malformed
 * (unknown mode bits, a state out of range, a READY module with no streams,
 * an NVIEW module with < 2 views, unknown depth semantics).
 */
bool
cli_query_lift_caps_malformed(const struct xrt_dp_lift_caps *caps);

/*!
 * Record live lift caps in @p r (probed = true, the malformed verdict, a note
 * naming @p source) and, when malformed and nothing failed before, set
 * CLI_SELFTEST_BAD_LIFT_CAPS. The CLI calls it with the running service's
 * caps (a DIAG `lift_get_properties`) -- the headless pass itself never
 * instantiates a lift module (the WARP probe was retired, ADR-053 §7.1).
 */
void
cli_query_set_lift_caps(struct cli_query_result *r, const struct xrt_dp_lift_caps *caps, const char *source);

struct target_conv_status;

/*!
 * ADR-053 (#2006): record a conversion pass (target_conv_status) in @p r --
 * the `conversion_providers` check's counts, rows and note -- and, when it
 * found a malformed descriptor and nothing failed before, set
 * CLI_SELFTEST_BAD_CONVERSION (exit 13). Absence never fails.
 */
void
cli_query_apply_conversion(struct cli_query_result *r, const struct target_conv_status *st);

void
cli_query_print_info_text(const struct cli_query_result *r);

void
cli_query_print_info_json(const struct cli_query_result *r);

void
cli_query_print_selftest_text(const struct cli_query_result *r);

void
cli_query_print_selftest_json(const struct cli_query_result *r);

#ifdef __cplusplus
}
#endif
