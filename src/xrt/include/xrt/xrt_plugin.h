// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Vendor plug-in negotiation interface.
 *
 * Defines the C ABI the DisplayXR runtime DLL uses to discover and
 * negotiate with vendor plug-in DLLs at `xrCreateInstance` time. The
 * runtime enumerates `HKLM\Software\DisplayXR\DisplayProcessors\*`
 * (Windows) — or, on POSIX, a JSON manifest directory under
 * `~/Library/Application Support/DisplayXR/DisplayProcessors/` (macOS)
 * or `${XDG_DATA_HOME:-~/.local/share}/DisplayXR/DisplayProcessors/`
 * (Linux) — loads each plug-in's DLL, resolves the single exported
 * entry point `xrtPluginNegotiate`, and asks it to identify itself.
 *
 * The plug-in returns an @ref xrt_plugin_iface vtable. The runtime
 * calls `probe()` to ask the plug-in whether it claims the current
 * system (e.g. "is a Leia SR display present?"). The first plug-in
 * whose probe succeeds wins; subsequent plug-ins are skipped.
 *
 * Logging, debug-variable tracking, metrics, and the limited-unique-id
 * generator are **NOT** plumbed through this iface — plug-ins reach
 * them by linking the runtime's `aux_imp.lib` import library. See
 * `docs/adr/ADR-019-vendor-plugin-aux-boundary.md`.
 *
 * The DP vtable returned by `create_dp_<api>` is unchanged from today —
 * the per-graphics-API factory typedefs in
 * `xrt_display_processor_<api>.h` are the canonical signatures and the
 * plug-in iface simply hands one back per supported API.
 *
 * @author David Fattal
 * @ingroup xrt_iface
 */

#pragma once

#include "xrt/xrt_compiler.h"
#include "xrt/xrt_component_settings.h"
#include "xrt/xrt_component_license.h"
#include "xrt/xrt_results.h"
#include "xrt/xrt_display_processor.h"
#include "xrt/xrt_display_processor_d3d11.h"
#include "xrt/xrt_display_processor_d3d12.h"
#include "xrt/xrt_display_processor_gl.h"
#include "xrt/xrt_display_processor_metal.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Forward declaration of the host's device interface (full def in
 * `xrt/xrt_device.h`). The plug-in iface only handles `xrt_device *`
 * by pointer, so a forward decl is sufficient at this layer.
 */
struct xrt_device;
struct xrt_rendering_mode;


/*!
 * Vendor-neutral physical-display info populated by
 * `xrt_plugin_iface::get_display_info`. Lets the runtime drop direct
 * vendor calls (`leiasr_*`, `sim_display_get_display_info`) from its
 * own translation units, satisfying ADR-019/plan goal §2.1 ("runtime
 * DLL has zero vendor identifiers in its link line").
 *
 * Forward-compat: the runtime sets `struct_size` to its own
 * `sizeof(struct xrt_plugin_display_info)` before calling
 * `get_display_info`; plug-ins MUST NOT write past that offset.
 * Field additions append at the end with no API version bump.
 */
struct xrt_plugin_display_info
{
	/*! `sizeof(struct xrt_plugin_display_info)` at the runtime's
	 *  compile time. The plug-in clamps its writes to this offset. */
	uint32_t struct_size;
	uint32_t reserved_0;

	/*! Physical display dimensions in meters. */
	float display_width_m;
	float display_height_m;

	/*! Nominal viewer position relative to display center, in meters.
	 *  Drives Kooima projection defaults when the app has no
	 *  external head tracking. */
	float nominal_viewer_x_m;
	float nominal_viewer_y_m;
	float nominal_viewer_z_m;

	/*! Native panel resolution in pixels. */
	uint32_t display_pixel_width;
	uint32_t display_pixel_height;

	/*! Vendor-recommended per-view scaling. 1.0 means "render at the
	 *  native panel resolution per view"; <1.0 means downscale. The
	 *  compositor reads this into `xrt_system_compositor_info::recommended_view_scale_*`.
	 *
	 *  **The rule:** `xrt_rendering_mode::view_scale_x/y` is the single source
	 *  of truth for view, tile and atlas sizing; this scalar is only a baseline
	 *  hint, so set it to 0 (the runtime then derives it from the mode table)
	 *  or to a value DERIVED FROM THE SAME NUMBERS as the active 3D mode's
	 *  scale — never to a second, independently computed figure.
	 *
	 *  Why it matters: the mode table sizes per-mode view dims, the worst-case
	 *  atlas and the compositor's tile grid, while this scalar sizes
	 *  `XrViewConfigurationView.recommended*`. If they disagree, an app is sized
	 *  per view from one number and tiled from the other, and a scalar larger
	 *  than the mode's scale declares an atlas too small to hold the real tiles.
	 *  The runtime also overwrites this scalar from the mode table on every
	 *  rendering-mode change, so a disagreeing value does not even survive. */
	float recommended_view_scale_x;
	float recommended_view_scale_y;

	/*! Display top-left in virtual-screen coordinates (Windows-style).
	 *  Used to position workspace windows over the 3D panel. Both
	 *  fields 0 means "no preference" / "display origin is the
	 *  desktop origin" — the sim_display path picks this. */
	int32_t display_screen_left;
	int32_t display_screen_top;

	/*! Eye-tracking mode bits supported by this display, as
	 *  understood by `XR_DXR_display_info`. Bit 0 = MANAGED, bit 1 =
	 *  MANUAL; 0 = no eye tracking at all. A typical hardware DP is
	 *  MANAGED-only (bit 0); sim_display declares 0 — its positions
	 *  are nominal, not tracked (`SIM_DISPLAY_FAKE_TRACKING=1`
	 *  re-enables MANUAL for hardware-free testing). Consistency rule
	 *  (#441): non-zero iff at least one rendering mode sets
	 *  XRT_RENDERING_MODE_FLAG_HAS_TRACKING in `mode_flags`. */
	uint32_t supported_eye_tracking_modes;

	/*! Default eye-tracking mode for sessions that don't override.
	 *  0 = MANAGED, 1 = MANUAL. */
	uint32_t default_eye_tracking_mode;

	/*! Panel refresh rate in milli-Hz (e.g. 60000 = 60 Hz). Integer so no
	 *  float crosses the ABI. 0 = unknown → the runtime keeps its own
	 *  default (the null compositor's frame pacer falls back to 20 FPS).
	 *  Drives `xrWaitFrame` pacing on the null-compositor (Android OOP)
	 *  path, where the DP plug-in owns present/weave and there is no
	 *  swapchain compositor to source vblank from. Append-only (struct_size
	 *  guards older plug-ins that don't write it). */
	uint32_t refresh_mhz;

	/*! `XRT_PLUGIN_DISPLAY_FLAG_*` bits qualifying the fields above. 0 from
	 *  every plug-in built before the field existed (the runtime zeroes the
	 *  struct and an older plug-in never writes this far), which reads as
	 *  exactly the old contract. Append-only. */
	uint32_t display_flags;

	/*! Reserved for alignment. Must be 0. */
	uint32_t reserved_1;
};

/*!
 * `xrt_plugin_display_info::display_flags`: `display_screen_left/top` is a
 * real position, even when it is (0, 0).
 *
 * Without the bit, (0, 0) has to mean "no preference" — sim_display reports
 * it, and so does a plug-in that could not resolve its panel — so the runtime
 * cannot tell it apart from a panel that IS the monitor at the desktop
 * origin, and falls back to claim, size and primary heuristics. With two
 * panels of one vendor and the primary one at (0, 0), those heuristics picked
 * the other panel as the head screen (#2577). A plug-in that set its origin
 * from an identified monitor (EDID record, SR enumeration, verified claim)
 * sets the bit; one that defaulted the fields leaves it clear.
 */
#define XRT_PLUGIN_DISPLAY_FLAG_SCREEN_ORIGIN_VALID (1u << 0)

/*!
 * Defined when this header carries `xrt_plugin_display_info::display_flags`
 * and @ref XRT_PLUGIN_DISPLAY_FLAG_SCREEN_ORIGIN_VALID: a plug-in built
 * against an older header can `#ifdef` its use.
 */
#define XRT_PLUGIN_HAS_DISPLAY_ORIGIN_VALID 1


/*
 *
 * Per-display vendor claims (issue #69 / ADR-015).
 *
 */

/*!
 * Vendor-neutral descriptor for one connected monitor, handed to the
 * plug-in's `xrt_plugin_iface::probe_displays`. Built by the runtime from
 * the vendor-neutral EDID enumerator (`os_display_edid`). The plug-in
 * echoes back `monitor_id` for the monitors it claims.
 *
 * Forward-compat: the runtime sets `struct_size` to its own
 * `sizeof(struct xrt_display_descriptor)` before the call; plug-ins MUST
 * NOT read past that offset.
 *
 * **Growth caveat (multi-screen M1):** `probe_displays` receives these as an
 * ARRAY, and a plug-in indexes it with its own compile-time `sizeof`, so
 * appending a field changes the array stride under every existing plug-in —
 * that is a layout break (an XRT_PLUGIN_API_VERSION_CURRENT bump), not the
 * free append `struct_size` suggests. New per-monitor facts go in a separate
 * struct passed by pointer instead (see @ref xrt_display_physical).
 */
struct xrt_display_descriptor
{
	/*! `sizeof(struct xrt_display_descriptor)` at the runtime's compile
	 *  time. The plug-in clamps its reads to this offset. */
	uint32_t struct_size;

	/*! Reserved for alignment. Must be 0. */
	uint32_t reserved_0;

	/*! Runtime-assigned monitor identifier, stable for this boot.
	 *  Derived from stable EDID identity (manufacturer/product/screen
	 *  position), not the transient HMONITOR. The plug-in echoes it back
	 *  in the matching @ref xrt_display_claim. */
	uint64_t monitor_id;

	/*! EDID bytes 8-9 (raw, as stored in EDID) — mirrors
	 *  `os_display_edid_monitor::manufacturer_id`. */
	uint16_t edid_manufacturer;

	/*! EDID bytes 10-11 (raw, as stored in EDID) — mirrors
	 *  `os_display_edid_monitor::product_id`. */
	uint16_t edid_product;

	/*! Monitor width/height in pixels (current mode). */
	uint32_t pixel_width;
	uint32_t pixel_height;

	/*! Current refresh rate in milli-Hz (e.g. 60000 = 60 Hz). Integer
	 *  so no float crosses the ABI. */
	uint32_t refresh_mhz;

	/*! Monitor top-left in virtual-screen coordinates. */
	int32_t screen_left;
	int32_t screen_top;

	/*! Bit 0 = primary monitor. Other bits reserved (must be 0). */
	uint32_t flags;
};

/*!
 * Physical facts about one monitor that @ref xrt_display_descriptor does not
 * carry (multi-screen M1), handed by pointer — never as an array — to
 * `xrt_plugin_iface::get_display_info_for_monitor`, so it can grow by
 * appending under `struct_size` with no ABI bump.
 *
 * The runtime sets `struct_size` to its own `sizeof`; a plug-in MUST NOT
 * read past it.
 */
struct xrt_display_physical
{
	/*! `sizeof(struct xrt_display_physical)` at the runtime's compile time. */
	uint32_t struct_size;

	/*! Reserved for alignment. Must be 0. */
	uint32_t reserved_0;

	/*! Physical size from EDID (detailed timing, else the basic block),
	 *  millimetres; 0 = unknown. */
	uint32_t physical_width_mm;
	uint32_t physical_height_mm;

	/*! The connector's device (native) mode; may differ from the
	 *  descriptor's pixel size under a scaled desktop. 0 = unknown. */
	uint32_t native_pixel_width;
	uint32_t native_pixel_height;
};

/*!
 * The screen a display processor is created for (multi-screen M2, ADR-047
 * D2): which monitor, where it sits on the desktop, and its physical facts.
 * Handed by pointer to `xrt_plugin_iface::create_dp_vk_for_screen` so the DP
 * can describe THAT screen (its own panel size, pixel size and desktop
 * origin) instead of the plug-in's one process-wide panel.
 *
 * The runtime sets `struct_size` to its own `sizeof`; a plug-in MUST NOT
 * read past it. Grows by appending (never passed as an array).
 */
struct xrt_screen_binding
{
	/*! `sizeof(struct xrt_screen_binding)` at the runtime's compile time. */
	uint32_t struct_size;

	/*! Reserved for alignment. Must be 0. */
	uint32_t reserved_0;

	/*! Registry monitor id (`xrt_display_descriptor::monitor_id`). */
	uint64_t monitor_id;

	/*! The monitor's desktop rect, in the space the OS places windows in
	 *  (X11: the root window). */
	int32_t desktop_left;
	int32_t desktop_top;
	uint32_t desktop_width;
	uint32_t desktop_height;

	/*! The connector's device (native) mode; 0 = unknown. Equal to the
	 *  desktop size exactly when window pixels reach the panel unresampled. */
	uint32_t native_pixel_width;
	uint32_t native_pixel_height;

	/*! EDID physical size, millimetres; 0 = unknown. */
	uint32_t physical_width_mm;
	uint32_t physical_height_mm;

	/*! Desktop compositor scale for this output; 0 = unknown. */
	float desktop_scale;

	/*! Reserved for alignment. Must be 0. */
	uint32_t reserved_1;

	/*! Vendor display identity for the plug-in's own SDK (e.g. the LeiaSR
	 *  `displayId` of SR-P1/P2); 0 = none. Opaque to the runtime. */
	uint64_t display_id;

	/*! Vendor serial from the winning claim ("" = n/a). */
	char serial[64];

	/*! OS output name (X11: RandR output, else the DRM connector); "" = unknown. */
	char device_name[64];
};

/*!
 * How sure a plug-in is that a monitor is its hardware. The runtime
 * resolves competing claims for the same monitor by highest confidence
 * (ties broken by registration ProbeOrder).
 */
enum xrt_display_claim_confidence
{
	XRT_DISPLAY_CLAIM_FALLBACK = 10, //!< sim_display: "anything unclaimed".
	/*!
	 * "My panel, but my backend cannot drive it yet" — e.g. a 3D panel whose
	 * vendor service has not authenticated it after a hotplug. It outranks a
	 * FALLBACK claim, so no other display processor weaves the panel, but the
	 * runtime makes NO display processor for it: the screen shows flat 2D (one
	 * view, no weave, the lens untouched) until the plug-in claims it for real
	 * and asks for a sweep (`xrt_plugin_host_iface::request_display_rescan`).
	 * Display hotplug, ADR-047 Amendment 8; announced by
	 * XRT_PLUGIN_HAS_CLAIM_PRESENT_NOT_READY. An older runtime treats it as an
	 * ordinary low claim, so the plug-in must also refuse to make a DP for it.
	 */
	XRT_DISPLAY_CLAIM_PRESENT_NOT_READY = 20,
	XRT_DISPLAY_CLAIM_EDID = 50,      //!< matched my EDID table.
	XRT_DISPLAY_CLAIM_VERIFIED = 100, //!< EDID + SDK/service/serial handshake.
};

/*!
 * Per-API bits for @ref xrt_display_claim::supported_apis. A set bit means
 * the plug-in's matching `create_dp_<api>` factory works for that monitor.
 * @{
 */
#define XRT_DP_API_BIT_VK (1u << 0)
#define XRT_DP_API_BIT_D3D11 (1u << 1)
#define XRT_DP_API_BIT_D3D12 (1u << 2)
#define XRT_DP_API_BIT_GL (1u << 3)
#define XRT_DP_API_BIT_METAL (1u << 4)
/*! @} */

/*!
 * Not an API but a capability HINT, carried in the same mask so it costs no
 * ABI change (ADR-060 R2, decision 4): this monitor's per-screen factories
 * (`create_dp_<api>_for_screen`, window NULL) can make a DP that declares
 * XRT_DP_SCANOUT_FLAG_PHASE_FROM_PRESENT_ORIGIN — e.g. the vendor SDK on this
 * box supports external weaver routing. It lets the runtime skip a windowless
 * create that is bound to be refused (a vendor weaver bring-up and teardown
 * for nothing). A HINT only: the instance's scanout bit stays the authority.
 * Bit clear (every plug-in built before it) = do not try. Kept far above the
 * API bits so a future API bit never collides with it.
 */
#define XRT_DP_API_BIT_HINT_WINDOWLESS_PHASE (1u << 24)

/*!
 * Defined when this header carries @ref XRT_DP_API_BIT_HINT_WINDOWLESS_PHASE
 * (and XRT_DP_SCANOUT_FLAG_PHASE_FROM_PRESENT_ORIGIN): a plug-in built against
 * an older header can `#ifdef` its use.
 */
#define XRT_PLUGIN_HAS_WINDOWLESS_PHASE_HINT 1

/*!
 * One monitor a plug-in claims, returned from
 * `xrt_plugin_iface::probe_displays`. Fixed layout (no `struct_size`): the
 * plug-in fills a runtime-provided array and returns a count, so growth is
 * via @ref xrt_display_descriptor (input) rather than this output struct.
 */
struct xrt_display_claim
{
	/*! Echoes the @ref xrt_display_descriptor::monitor_id being claimed. */
	uint64_t monitor_id;

	/*! @ref xrt_display_claim_confidence. */
	uint32_t confidence;

	/*! Bitmask of @ref XRT_DP_API_BIT_ values — which `create_dp_<api>`
	 *  factories work for this monitor. */
	uint32_t supported_apis;

	/*! Vendor device serial (e.g. Leia FPC) tying this monitor to a
	 *  specific camera/calibration unit; empty string if not applicable. */
	char serial[64];
};

/*!
 * Generic state of the vendor platform a plug-in drives (ADR-045), reported
 * through `xrt_plugin_iface::get_platform_state`. Vendor-neutral by design:
 * the runtime acts only on these values and shows the plug-in's hint string
 * verbatim; it never learns what the platform is.
 *
 * Values are stable ABI (appended only).
 */
enum xrt_plugin_platform_state
{
	//! Not reported: slot absent (older plug-in), call returned false, or a
	//! value this runtime does not know. Treated as "carry on as before".
	XRT_PLUGIN_PLATFORM_STATE_UNKNOWN = 0,
	//! Platform installed, running, and its display is attached.
	XRT_PLUGIN_PLATFORM_STATE_READY = 1,
	//! The vendor platform runtime is not installed on this machine.
	XRT_PLUGIN_PLATFORM_STATE_PLATFORM_ABSENT = 2,
	//! Installed, but its service/daemon is not running (yet).
	XRT_PLUGIN_PLATFORM_STATE_PLATFORM_NOT_RUNNING = 3,
	//! Platform present and running, but none of its displays is attached.
	XRT_PLUGIN_PLATFORM_STATE_NO_DISPLAY = 4,
	//! Platform present but unusable by this plug-in (version too old/new,
	//! unsupported OS or GPU, ...). The hint says what.
	XRT_PLUGIN_PLATFORM_STATE_INCOMPATIBLE = 5,
};

/*!
 * Bits for @ref xrt_plugin_platform_status::flags.
 * @{
 */
/*!
 * This plug-in is a FALLBACK (e.g. the vendor-neutral simulation display):
 * it claims any system so the runtime always has a display processor. The
 * runtime adopts a better plug-in on re-probe only while the active one
 * carries this bit — the "no live swap" rule (ADR-045 D3). Vendor plug-ins
 * MUST NOT set it.
 */
#define XRT_PLUGIN_PLATFORM_FLAG_FALLBACK (1u << 0)
/*!
 * Platform remedy (ADR-045 Amendment 2026-11-22): the vendor platform works,
 * but an update is available and recommended. ADVISORY ONLY — the runtime
 * shows a notice (cli, tray, Dashboard) and changes nothing else: loading,
 * selection and the self-test verdict are exactly as without the bit.
 */
#define XRT_PLUGIN_PLATFORM_FLAG_UPDATE_RECOMMENDED (1u << 1)
/*!
 * Platform remedy (ADR-045 Amendment 2026-11-22): the vendor platform needs
 * an update. Informational too: the runtime shows a stronger notice and
 * NEVER gates loading or selection on it. A plug-in that genuinely cannot run
 * must ALSO report a non-READY @ref xrt_plugin_platform_state (typically
 * @ref XRT_PLUGIN_PLATFORM_STATE_INCOMPATIBLE) and decline its probe — the
 * state, not this bit, is what the runtime acts on. When both remedy bits
 * are set, REQUIRED wins.
 */
#define XRT_PLUGIN_PLATFORM_FLAG_UPDATE_REQUIRED (1u << 2)
/*! @} */

/*! Size of @ref xrt_plugin_platform_status::hint, including the NUL. */
#define XRT_PLUGIN_PLATFORM_HINT_MAX 128
/*! Size of @ref xrt_plugin_platform_status::installed_version and
 *  ::required_version, including the NUL. */
#define XRT_PLUGIN_PLATFORM_VERSION_MAX 32
/*! Size of @ref xrt_plugin_platform_status::action_label, including the NUL. */
#define XRT_PLUGIN_PLATFORM_ACTION_LABEL_MAX 64
/*! Size of @ref xrt_plugin_platform_status::action_url, including the NUL. */
#define XRT_PLUGIN_PLATFORM_ACTION_URL_MAX 256

/*!
 * Out-param of `xrt_plugin_iface::get_platform_state`. The runtime sets
 * @ref struct_size and zero-fills the rest before the call; the plug-in
 * MUST NOT write past `struct_size`. Grows append-only — by consuming
 * @ref reserved or by appending after it, every addition gated by
 * `struct_size` — with no ABI bump.
 *
 * The platform-remedy fields after @ref reserved (ADR-045 Amendment
 * 2026-11-22) are such an append. A plug-in writes one only when
 * `XRT_PLUGIN_PLATFORM_STATUS_HAS(out_status, field)` is true, so an older
 * runtime that passes the pre-amendment size never has them written; a
 * newer runtime reads them as empty from a plug-in that predates them,
 * because it zero-filled them.
 */
struct xrt_plugin_platform_status
{
	/*! `sizeof(struct xrt_plugin_platform_status)` as the RUNTIME knows it. */
	uint32_t struct_size;

	/*! @ref xrt_plugin_platform_state value. */
	uint32_t state;

	/*! Bitmask of `XRT_PLUGIN_PLATFORM_FLAG_*`. */
	uint32_t flags;

	/*! Reserved for alignment. Must be 0. */
	uint32_t reserved_0;

	/*!
	 * Short, user-facing, vendor-written hint, UTF-8, NUL-terminated,
	 * truncated to fit — e.g. what to install or plug in. Empty when there
	 * is nothing to say (typically READY). Shown verbatim by the runtime's
	 * diagnostics (cli, tray); never parsed.
	 */
	char hint[XRT_PLUGIN_PLATFORM_HINT_MAX];

	/*! Reserved for future fields. Plug-ins MUST leave these 0. */
	uint64_t reserved[8];

	/*
	 * Platform remedy (ADR-045 Amendment 2026-11-22). Appended after
	 * @ref reserved: each is present only when `struct_size` covers it
	 * (`XRT_PLUGIN_PLATFORM_STATUS_HAS`). All UTF-8, NUL-terminated,
	 * truncated to fit; empty = absent. Vendor-written, shown verbatim by
	 * the runtime's diagnostics, never parsed. Meaningful together with
	 * @ref XRT_PLUGIN_PLATFORM_FLAG_UPDATE_RECOMMENDED /
	 * @ref XRT_PLUGIN_PLATFORM_FLAG_UPDATE_REQUIRED.
	 */

	/*! The vendor platform version installed now, e.g. "1.34.2". */
	char installed_version[XRT_PLUGIN_PLATFORM_VERSION_MAX];

	/*! The version the update brings (or the minimum the plug-in needs). */
	char required_version[XRT_PLUGIN_PLATFORM_VERSION_MAX];

	/*! Short label for the action, e.g. "Download the update". */
	char action_label[XRT_PLUGIN_PLATFORM_ACTION_LABEL_MAX];

	/*!
	 * Where the user gets the update. MUST be an absolute `https://` URL;
	 * the runtime drops anything else (and anything with spaces, quotes or
	 * control characters) and shows the notice without a link.
	 */
	char action_url[XRT_PLUGIN_PLATFORM_ACTION_URL_MAX];
};

/*!
 * True when the runtime-provided @p status (a `struct
 * xrt_plugin_platform_status *`) has room for @p field — i.e. the runtime
 * that set `struct_size` knows that field. A plug-in MUST check this before
 * writing any field appended after @ref xrt_plugin_platform_status::reserved.
 */
#define XRT_PLUGIN_PLATFORM_STATUS_HAS(status, field)                                                                  \
	((status) != NULL && (size_t)(status)->struct_size >=                                                          \
	                         offsetof(struct xrt_plugin_platform_status, field) + sizeof((status)->field))


/*
 *
 * API versioning.
 *
 */

/*!
 * Plug-in ABI version (major). Bumped on a non-additive layout change in the
 * structs declared in this header **OR** in the display-processor vtables
 * (`xrt_display_processor` + the per-API vtables/factory contracts in
 * `xrt_display_processor_<api>.h`), which are part of this ABI even though they
 * live in their own headers and are handed back by `create_dp_<api>`.
 *
 * As of major **v2** (ADR-020 rules 1–3), the DP vtables ALSO carry a
 * `struct_size` header — exactly like the structs in this file. So a
 * pure-additive change to a DP vtable (a method appended at the END, covered by
 * `struct_size`) is NOT a version bump: a newer runtime treats slots past an
 * older plug-in's `struct_size` as absent, and an older runtime ignores slots
 * it doesn't know about. Reordering, removing, or signature-changing a slot —
 * or inserting anywhere but the end — IS a major bump. The compile-time
 * tripwires at the end of each `xrt_display_processor*.h` fail the build if a
 * vtable's layout changes without updating the asserts, forcing a conscious
 * version bump. See ADR-020 for the full policy.
 *
 * Compatibility rule (ADR-020 rule 2/3): same major == compatible; a different
 * major is **rejected by the loader** (`target_plugin_loader.c`) — it must not
 * call through a mismatched vtable. Numbers grow forward.
 *
 * v1 → v2 history: v1 DP vtables had no `struct_size` and were read at fixed
 * offsets, so any layout change silently broke older plug-ins (the
 * standalone-VK weave regression). v2 is the one-time break that introduces the
 * `struct_size` header on the DP vtables and turns the loader's version *log*
 * into an enforced *reject*. ABI-v1 plug-ins (≤ leia v1.0.5) are rejected and
 * must rebuild against v2 headers.
 *
 * v2 → v3 history (#441): `xrt_rendering_mode` gained `mode_flags`
 * (bit 0 = XRT_RENDERING_MODE_FLAG_HAS_TRACKING) + `reserved[3]` in its
 * vendor-provided section. The array is embedded by value in `xrt_device`
 * (created by the plug-in), so the element-stride change is a layout break.
 * The flags word + reserved padding exist so future per-mode capabilities are
 * new bits, not new fields — v3 is intended to be the last rendering-mode
 * layout break.
 *
 * v3 → v4 history (#573): the chroma-key transparency mechanism was deleted
 * everywhere. The `set_chroma_key` slot is removed from all five DP vtables (base
 * + d3d11/d3d12/gl/metal), shifting every slot after it — a layout break. The
 * D3D12 and GL DP vtables gain `set_transparent_background` (the chroma-key-free
 * transparency enable the other variants already had), and the extension struct
 * drops `chromaKeyColor` (XR_DXR_win32_window_binding SPEC_VERSION 7→8). True
 * transparency (alpha-capable swapchain + transparent present) is the sole path.
 *
 * v4 → v5 history (#757): `struct vk_bundle` — whose raw pointer crosses the
 * runtime → plug-in boundary via the VK DP factory — gained ABI-parity #else
 * placeholder members for every `VK_USE_PLATFORM_*`-conditional PFN slot, so
 * its layout no longer varies with feature *detection* at configure time
 * (pkg-config finding wayland-client etc.). For any config that previously
 * compiled without one of those platform macros this inserts members — a
 * layout break versus v4 binaries — but it is the LAST such break: the layout
 * is now identical across configs by construction. The Linux VK DP contract
 * also newly guarantees the dma-buf import extension set on the app device
 * (VK_EXT_external_memory_dma_buf + VK_EXT_image_drm_format_modifier,
 * desktop-background capture).
 *
 * v5 addendum (#1243, additive — NOT a bump): the v5 "identical across
 * configs" guarantee for `vk_bundle` has holes — `os_mutex` (embedded via
 * `vk_bundle_queue queues[2]`) carries `#ifndef NDEBUG` fields, and several
 * `#if defined(VK_*)` members lack the parity `#else` (they track the Vulkan
 * headers version, not our config). Until a major closes those holes, the
 * iface's appended `vk_bundle_abi_size` fingerprint lets the loader refuse a
 * mismatched pairing instead of dispatching through a skewed table.
 */
#define XRT_PLUGIN_API_VERSION_1 1
#define XRT_PLUGIN_API_VERSION_2 2
#define XRT_PLUGIN_API_VERSION_3 3
#define XRT_PLUGIN_API_VERSION_4 4
#define XRT_PLUGIN_API_VERSION_5 5

/*!
 * The version the runtime / plug-in is built against at compile time.
 * Plug-in DLLs returning a different value from `xrtPluginNegotiate`'s
 * `*out_plugin_api_version` are rejected by the runtime (ADR-020 rule 3) with a
 * logged error, and the loader falls back to the next plug-in / sim_display.
 */
#define XRT_PLUGIN_API_VERSION_CURRENT XRT_PLUGIN_API_VERSION_5

/*!
 * The single exported symbol every plug-in DLL must provide. C linkage,
 * no name mangling. Spelled here as a literal so the runtime's
 * `GetProcAddress` / `dlsym` call doesn't drift from the plug-in side.
 */
#define XRT_PLUGIN_ENTRYPOINT_NAME "xrtPluginNegotiate"

/*!
 * Linkage decoration plug-ins should put on their `xrtPluginNegotiate`
 * definition. Resolves to `__declspec(dllexport)` on Windows and the
 * `default` visibility attribute everywhere else. The runtime does NOT
 * use this — it builds a static library out of the plug-in entry point
 * spelled as an ordinary function; the macro only matters in plug-in
 * builds.
 *
 * Usage in a plug-in TU:
 * @code
 *   XRT_PLUGIN_EXPORT xrt_result_t
 *   xrtPluginNegotiate(uint32_t runtime_api_version,
 *                      const struct xrt_plugin_host_iface *host,
 *                      struct xrt_plugin_iface **out_iface,
 *                      uint32_t *out_plugin_api_version)
 *   { ... }
 * @endcode
 */
#if defined(_WIN32) || defined(__CYGWIN__)
#define XRT_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define XRT_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define XRT_PLUGIN_EXPORT
#endif


/*
 *
 * Opaque types.
 *
 */

/*!
 * Opaque per-plug-in instance handle. The plug-in defines the concrete
 * layout; the runtime treats it as a `void *` keyed off `probe()`'s
 * out-param and passes it back to every subsequent vtable call.
 */
struct xrt_plugin_instance;


/*
 *
 * Iface definitions.
 *
 */

/*!
 * Host-supplied callbacks the plug-in may call. In v1 this is
 * intentionally minimal — the established channel for logging, debug-var
 * tracking, metrics, and unique-id generation is the runtime's aux
 * export surface (see ADR-019). The `reserved[]` array provides room to
 * add future host-supplied callbacks (e.g. plug-in-to-runtime eye-
 * position publish per PR #251) without bumping
 * @ref XRT_PLUGIN_API_VERSION_CURRENT.
 *
 * Forward-compat rules:
 *   - Plug-ins MUST NOT dereference any field whose offset is at or past
 *     `host->struct_size`.
 *   - The runtime MAY introduce new callbacks by repurposing reserved
 *     slots in later API versions; doing so bumps
 *     @ref XRT_PLUGIN_API_VERSION_CURRENT and grows `struct_size`.
 *
 * Lifetime: valid for the duration of the `xrtPluginNegotiate` call and
 * for the lifetime of the negotiated plug-in (i.e. until the runtime
 * calls `xrt_plugin_iface::destroy`).
 */
struct xrt_plugin_host_iface
{
	/*!
	 * `sizeof(struct xrt_plugin_host_iface)` at the runtime's compile
	 * time. Lets plug-ins built against an older header detect that the
	 * runtime is newer than they know about and refuse to read past
	 * this offset.
	 */
	uint32_t struct_size;

	/*!
	 * The API version the runtime advertises. Identical to the
	 * `runtime_api_version` parameter passed to `xrtPluginNegotiate`,
	 * duplicated here as a structural cross-check.
	 */
	uint32_t host_api_version;

	/*!
	 * Return the host's Android `JavaVM *` (cast to `void *`), or NULL if
	 * the host has none (non-Android runtime, or the app never supplied it
	 * via `XrInstanceCreateInfoAndroidKHR` / `XrLoaderInitInfoAndroidKHR`).
	 *
	 * Android plug-ins need the host's `JavaVM` to initialize vendor SDKs
	 * (e.g. CNSDK's `PlatformInitArgs.javaVM`). A plug-in that statically
	 * links the runtime's `aux_android` ends up with its own *private*,
	 * never-populated copy of the VM globals (hidden-visibility binds
	 * locally), so it MUST obtain the VM through this host callback rather
	 * than calling `android_globals_get_vm()` itself.
	 *
	 * Carved out of the former `reserved[]` block: `struct_size` is
	 * unchanged and the slot was previously zero-initialized, so older
	 * plug-ins (which never read it) are unaffected and no
	 * @ref XRT_PLUGIN_API_VERSION_CURRENT bump is needed. Plug-ins MUST
	 * NULL-check before calling.
	 */
	void *(*get_android_vm)(void);

	/*!
	 * Return the host's Android Activity `jobject` (as `void *`), or NULL.
	 * Companion to @ref get_android_vm; same back-compat contract. Plug-ins
	 * MUST NULL-check before calling.
	 */
	void *(*get_android_activity)(void);

	/*!
	 * Return an Android `Context` (as a jobject `void *`) whose
	 * `getClassLoader()` can resolve classes shipped in the **runtime's**
	 * APK, or NULL when the host cannot provide one.
	 *
	 * ADR-036 D2/D5, #1037: with the compositor and the vendor plug-in
	 * running IN THE APP's process, the vendor SDK's Java glue must still
	 * come from the runtime — an app must never bundle a vendor AAR
	 * (ADR-025). A vendor SDK that builds its own `DexClassLoader` takes
	 * the parent loader from the `Context` it is handed, so a Context made
	 * with `createPackageContext(<runtime pkg>,
	 * CONTEXT_INCLUDE_CODE | CONTEXT_IGNORE_SECURITY)` is all it takes for
	 * the vendor's classes to resolve out of the runtime APK. This mirrors
	 * how the runtime already hosts `org.freedesktop.monado.ipc.Client`
	 * (`loadClassFromRuntimeApk`, `ipc/android/ipc_client_android.cpp`).
	 *
	 * **Use it ONLY for class loading.** It is a class-hosting Context: it
	 * still runs under the app's uid, so `getPackageManager()` visibility
	 * and `bindService()` identity remain the app's, and it is not an
	 * Activity. Activity-typed vendor calls (orientation limiting,
	 * permission dialogs) MUST keep using @ref get_android_activity.
	 *
	 * Out-of-process (the runtime service) the "runtime package" is the
	 * calling process itself, so the host returns its own Context and the
	 * slot is a no-op that costs the plug-in nothing.
	 *
	 * The returned reference is a JNI global ref owned by the host and
	 * cached for the process lifetime; the plug-in MUST NOT delete it.
	 *
	 * Carved out of the former `reserved[]` block, exactly as
	 * @ref get_android_vm was: `struct_size` is unchanged and the slot was
	 * previously zero-initialized, so older plug-ins are unaffected and no
	 * @ref XRT_PLUGIN_API_VERSION_CURRENT bump is needed. Plug-ins MUST
	 * NULL-check before calling.
	 */
	void *(*get_android_class_host_context)(void);

	/*!
	 * Answer whether an Android package is VISIBLE to the calling process,
	 * i.e. whether `PackageManager.getPackageInfo(package_name, 0)` resolves
	 * rather than throwing `NameNotFoundException`. Returns false when it is
	 * not visible, when the host cannot answer, or on any JNI trouble.
	 *
	 * **Why this exists (runtime#1079).** Android enforces package
	 * visibility per CALLING UID. Out-of-process the vendor display
	 * processor ran in the runtime service's uid, whose manifest declares
	 * the vendor service packages in its `<queries>`. In-process
	 * (Architecture A, ADR-036 D2) the very same code runs in the APP's uid,
	 * so visibility is now the APP's manifest to declare — and the runtime
	 * cannot grant it on the app's behalf. `createPackageContext(...,
	 * CONTEXT_IGNORE_SECURITY)` (@ref get_android_class_host_context) fixes
	 * class LOADING only; it transfers no visibility.
	 *
	 * The failure this prevents is brutally undiagnosable without it: a
	 * vendor core loader queries its service package, ignores the thrown
	 * `NameNotFoundException`, and hands the resulting NULL jobject to the
	 * next JNI call — which trips CheckJNI and ABORTS the app from inside
	 * closed vendor code, with a stack that names neither the package nor
	 * the manifest. Once control is inside that loader nothing can catch it,
	 * so the only defence is to ASK FIRST: a plug-in should probe every
	 * package its SDK will bind, and on a miss fail cleanly (the loader then
	 * degrades to no-DP) while logging the exact `<package>` lines the app
	 * is missing.
	 *
	 * The probe runs against the APP's Context — which is the whole point,
	 * since that is the uid whose visibility decides the outcome.
	 *
	 * @param package_name NUL-terminated Android package name, e.g.
	 *                     `"com.example.display.config"`. Must not be NULL.
	 *
	 * Carved out of the former `reserved[]` block, exactly as
	 * @ref get_android_class_host_context was: `struct_size` is unchanged
	 * and the slot was previously zero-initialized, so older plug-ins are
	 * unaffected and no @ref XRT_PLUGIN_API_VERSION_CURRENT bump is needed.
	 * Plug-ins MUST NULL-check before calling.
	 */
	bool (*android_package_is_visible)(const char *package_name);

	/*!
	 * Tell the runtime that the set of displays this plug-in can drive may
	 * have changed — a panel came up or went away on the vendor side (its
	 * service re-authenticated a hotplugged panel, its topology event fired).
	 * The runtime then re-runs the per-monitor claim sweep (ADR-047
	 * Amendment 8): it re-enumerates the monitors, re-probes every plug-in
	 * that is not a claim source yet (so a plug-in that DECLINED at instance
	 * create is probed again), calls `probe_displays` on every source and
	 * publishes the new screen table to live sessions. The request is
	 * debounced and served on a runtime worker thread, never synchronously:
	 * a plug-in may call it from any thread, including its vendor SDK's event
	 * thread and while holding its own locks, and it returns at once.
	 *
	 * The OS display-reconfiguration event already triggers the same sweep;
	 * this slot exists for the gap after it — a vendor backend that only
	 * recognises the panel a few seconds after the OS saw the monitor.
	 *
	 * @param reason  Short free text for the runtime's log (may be NULL).
	 *
	 * The function pointer stays valid for the process lifetime (it lives in
	 * the runtime), so a plug-in may copy it at negotiate time and call it
	 * later — even after its probe() declined. Carved out of the former
	 * `reserved[]` block like the slots above: `struct_size` is unchanged and
	 * an older runtime leaves it zero, so plug-ins MUST NULL-check it, and no
	 * @ref XRT_PLUGIN_API_VERSION_CURRENT bump is needed. Announced by
	 * @ref XRT_PLUGIN_HOST_HAS_DISPLAY_RESCAN.
	 */
	void (*request_display_rescan)(const char *reason);

	/*!
	 * The one options contract (ADR-054 decision 7, N3c): the plug-in's
	 * per-component settings, read ONLY through this slot — never `getenv`,
	 * never an ad-hoc vendor registry key — with `id` = the plug-in's own
	 * `iface->id`. The runtime resolves `DXR_DP_<ID>_<KEY>` in the hosting
	 * process's environment, then the per-user store, then the registration
	 * row's `Settings\<KEY>` / manifest `settings`
	 * (`xrt/xrt_component_settings.h`; `displayxr-cli dp options|set|unset`).
	 * The pointer lives in the runtime for the process lifetime, so a plug-in
	 * may copy it at negotiate time (as for @ref request_display_rescan) and
	 * read later; read at init and cache, not per frame.
	 *
	 * Carved out of the former `reserved[]` block like the slots above:
	 * `struct_size` is unchanged and an older runtime leaves it zero, so
	 * plug-ins MUST NULL-check it (and cover-check `struct_size`), and no
	 * @ref XRT_PLUGIN_API_VERSION_CURRENT bump is needed. Announced by
	 * @ref XRT_PLUGIN_HOST_HAS_GET_SETTING.
	 */
	xrt_component_get_setting_fn_t get_setting;

	/*!
	 * Android: may THIS process open a camera right now, as far as the
	 * platform's camera app-op is concerned? Returns one of
	 * `XRT_PLUGIN_ANDROID_CAMERA_ACCESS_*`.
	 *
	 * A plug-in that sources a camera from inside the runtime's service
	 * process (ADR-043) opens it as the runtime's uid, whose camera access is
	 * "only while in use": the app-op is allowed only while the uid's state,
	 * as the app-op service has COMMITTED it, is a foreground one that carries
	 * the camera capability. The runtime gets that from the app that binds it
	 * (`BIND_INCLUDE_CAPABILITIES`), and the app-op service may apply the new
	 * state late: up to Android 13 it holds a change from "foreground service"
	 * to "bound to the top app" for its settle time (5 s by default), and
	 * every `openCamera` in that window is refused with
	 * `ERROR_CAMERA_DISABLED`. A refused open is not free (it is logged by the
	 * camera service, and a plug-in that hands a tracking camera over around
	 * the open churns that hand-over), so ask first:
	 *
	 * - `ALLOWED`: open now.
	 * - `WAITING`: the mode is "only while in use" and the uid's committed
	 *   state does not allow it now. An open would be refused. It may lift by
	 *   itself (the settle time) or not (the consumer's app is not in the
	 *   foreground, a device policy or the privacy toggle restricts the
	 *   camera): bound the wait and fall back to opening.
	 * - `DENIED`: the permission or the app-op itself says no; waiting does
	 *   not help.
	 * - `UNKNOWN`: the host cannot answer (not the runtime's service process,
	 *   an OS before Android 10, any JNI trouble). Behave as if this slot did
	 *   not exist.
	 *
	 * @param wait_ms 0 = answer at once. Otherwise block for up to this long
	 *                while the answer is `WAITING` and return as soon as it is
	 *                anything else (the host watches the app-op, so the return
	 *                is prompt). Keep it short (<= a few hundred ms) and call
	 *                again: the call cannot be interrupted.
	 *
	 * Callable from any thread; it has no side effect on the camera service.
	 * Carved out of the former `reserved[]` block like the slots above:
	 * `struct_size` is unchanged and an older runtime leaves it zero, so
	 * plug-ins MUST NULL-check it, and no @ref XRT_PLUGIN_API_VERSION_CURRENT
	 * bump is needed. Announced by
	 * @ref XRT_PLUGIN_HOST_HAS_ANDROID_CAMERA_ACCESS.
	 */
	int32_t (*android_camera_access)(uint32_t wait_ms);

	/*!
	 * Reserved space for forward-compatible host-supplied callbacks.
	 * Plug-ins MUST NOT dereference any reserved slot.
	 */
	void *reserved[7];
};

/*!
 * Defined when this header carries the
 * @ref xrt_plugin_host_iface::android_camera_access slot and its
 * `XRT_PLUGIN_ANDROID_CAMERA_ACCESS_*` answers, so a plug-in that must also
 * compile against an older runtime header can `#ifdef`-guard its use.
 */
#define XRT_PLUGIN_HOST_HAS_ANDROID_CAMERA_ACCESS 1

//! @ref xrt_plugin_host_iface::android_camera_access: the host cannot answer.
#define XRT_PLUGIN_ANDROID_CAMERA_ACCESS_UNKNOWN 0
//! The camera app-op is allowed for this process now.
#define XRT_PLUGIN_ANDROID_CAMERA_ACCESS_ALLOWED 1
//! "Only while in use", and the uid's committed state does not allow it now.
#define XRT_PLUGIN_ANDROID_CAMERA_ACCESS_WAITING 2
//! The permission or the app-op itself denies the camera.
#define XRT_PLUGIN_ANDROID_CAMERA_ACCESS_DENIED 3

/*!
 * Defined when this header carries the
 * @ref xrt_plugin_host_iface::get_setting slot (the one options contract,
 * ADR-054 decision 7 / N3c), so a plug-in that must also compile against an
 * older runtime header can `#ifdef`-guard its use.
 */
#define XRT_PLUGIN_HOST_HAS_GET_SETTING 1

/*!
 * Defined when this header carries the
 * @ref xrt_plugin_host_iface::get_android_class_host_context slot, so a plug-in
 * that must also compile against an older runtime header (which lacks the
 * field) can `#ifdef`-guard its use — the same coupled-ABI-addition pattern the
 * display-processor slots use (see `XRT_DP_VK_HAS_WINDOW_SCREEN_RECT`).
 * #1037 / ADR-036 D2.
 */
#define XRT_PLUGIN_HOST_HAS_CLASS_HOST_CONTEXT 1

/*!
 * Defined when this header carries the
 * @ref xrt_plugin_host_iface::android_package_is_visible slot, so a plug-in that
 * must also compile against an older runtime header (which lacks the field) can
 * `#ifdef`-guard its use. runtime#1079 / ADR-036 D2.
 */
#define XRT_PLUGIN_HOST_HAS_ANDROID_PACKAGE_VISIBILITY 1

/*!
 * Defined when this header carries the
 * @ref xrt_plugin_host_iface::request_display_rescan slot (display hotplug,
 * ADR-047 Amendment 8), so a plug-in that must also compile against an older
 * runtime header can `#ifdef`-guard its use.
 */
#define XRT_PLUGIN_HOST_HAS_DISPLAY_RESCAN 1

/*!
 * Defined when this header carries @ref XRT_DISPLAY_CLAIM_PRESENT_NOT_READY
 * (display hotplug, ADR-047 Amendment 8).
 */
#define XRT_PLUGIN_HAS_CLAIM_PRESENT_NOT_READY 1

/*
 *
 * Stereo camera source (ADR-043, XR_DXR_stereo_camera).
 *
 * A display's stereo camera — usually the one its eye tracker looks through —
 * produced by the plug-in from its own stack WITHOUT taking the device from
 * the tracker. The runtime service owns threads, fan-out, rectification,
 * format conversion, transport, consent and the in-use indicator; the plug-in
 * owns reading + decoding frames and, per camera index, the calibration of
 * THAT camera's device (one camera per device; several devices = several
 * cameras, each keyed by its own device_identity).
 * Graphics-API-neutral on purpose: a camera is a sensor, not a weaver, and it
 * must not share a lifetime with a display processor that is recreated on
 * presenter changes. Slots on @ref xrt_plugin_iface (appended, ADR-020).
 *
 */

//! @ref xrt_plugin_stereo_camera_info::flags — values equal the
//! XrStereoCameraFlagsDXR bits (static-asserted in the state tracker).
#define XRT_PLUGIN_STEREO_CAMERA_SHARED_WITH_EYE_TRACKING (1u << 0)
#define XRT_PLUGIN_STEREO_CAMERA_USER_FACING (1u << 1)
#define XRT_PLUGIN_STEREO_CAMERA_CALIBRATED (1u << 2)
#define XRT_PLUGIN_STEREO_CAMERA_NATIVELY_RECTIFIED (1u << 3)
#define XRT_PLUGIN_STEREO_CAMERA_MONOCHROME (1u << 4)
//! Service-set (spec v7): a RECTIFIED stream delivers rectified frames. A
//! plug-in never sets it; the service clears it and derives it per camera.
#define XRT_PLUGIN_STEREO_CAMERA_RECTIFIABLE (1u << 5)

//! Pixel formats a plug-in delivers (values equal XrStereoCameraFormatDXR).
enum xrt_plugin_stereo_camera_format
{
	XRT_PLUGIN_STEREO_CAMERA_FORMAT_GRAY8 = 1,
	XRT_PLUGIN_STEREO_CAMERA_FORMAT_NV12 = 2,
	XRT_PLUGIN_STEREO_CAMERA_FORMAT_BGRA8 = 3,
	/*!
	 * XR_DXR_stereo_camera v9 (§9c): a frame of a camera in GPU delivery
	 * (@ref xrt_plugin_iface::stereo_camera_set_delivery). It carries no
	 * pixels (planes NULL, pitches 0); width / height are the side-by-side
	 * extent after crop + turn, as CPU delivery would pack it. The buffers come
	 * from @ref xrt_plugin_iface::stereo_camera_take_gpu_frame. Never a value
	 * of xrt_plugin_stereo_camera_info::format.
	 */
	XRT_PLUGIN_STEREO_CAMERA_FORMAT_GPU_PAIR = 0x100,
};

//! Lens models (values equal XrStereoCameraDistortionModelDXR).
enum xrt_plugin_stereo_camera_distortion
{
	XRT_PLUGIN_STEREO_CAMERA_DISTORTION_NONE = 0,
	XRT_PLUGIN_STEREO_CAMERA_DISTORTION_RADTAN5 = 1,
	XRT_PLUGIN_STEREO_CAMERA_DISTORTION_RADTAN8 = 2,
	XRT_PLUGIN_STEREO_CAMERA_DISTORTION_KB4 = 3,
};

//! Result of @ref xrt_plugin_iface::stereo_camera_wait_frame.
enum xrt_plugin_stereo_camera_wait
{
	//! @p out holds a new frame; call stereo_camera_release_frame when done.
	XRT_PLUGIN_STEREO_CAMERA_WAIT_OK = 0,
	//! No frame within the timeout (source up; e.g. tracker warming up).
	XRT_PLUGIN_STEREO_CAMERA_WAIT_TIMEOUT = 1,
	//! The source is temporarily not delivering (tracker stopped).
	XRT_PLUGIN_STEREO_CAMERA_WAIT_SUSPENDED = 2,
	//! The source failed or went away; the runtime closes it.
	XRT_PLUGIN_STEREO_CAMERA_WAIT_ERROR = 3,
};

/*!
 * @ref xrt_plugin_stereo_camera_info::frame_orientation: the clockwise turn that
 * makes the frame the plug-in delivers (the whole side-by-side image) upright in
 * the device's NATURAL orientation — Camera2 SENSOR_ORIENTATION semantics for the
 * delivered frame, after any turn the plug-in itself applied. Fixed per camera.
 * 0 = UNKNOWN on purpose, so a plug-in that does not write the field (or predates
 * it) reads as unknown and consumers keep their own fallback.
 */
enum xrt_plugin_stereo_camera_frame_orientation
{
	XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_UNKNOWN = 0,
	XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_0 = 1,   //!< already upright in the natural orientation
	XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_90 = 2,  //!< turn 90 deg clockwise to make it upright
	XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_180 = 3, //!< turn 180 deg
	XRT_PLUGIN_STEREO_CAMERA_FRAME_ORIENTATION_270 = 4, //!< turn 270 deg clockwise
};

/*!
 * One camera, as a plug-in describes it. The runtime sets @ref struct_size to
 * its own size before the call; the plug-in must not write past it.
 */
struct xrt_plugin_stereo_camera_info
{
	uint32_t struct_size;
	//! Human-readable, UTF-8 ("Built-in 3D camera").
	char display_name[128];
	//! Stable device key (e.g. the panel serial). The SERVICE hashes it per
	//! consumer; it is never exported to clients.
	char device_identity[128];
	//! The OS's id of the physical device the frames come from, or "".
	char platform_device_hint[256];
	//! XRT_PLUGIN_STEREO_CAMERA_* bits.
	uint32_t flags;
	//! Native per-eye size.
	uint32_t eye_width;
	uint32_t eye_height;
	/*!
	 * What the source delivers, Hz — ONLY if the plug-in actually knows it
	 * (a vendor-provided value, or one it measured on an earlier open). 0 =
	 * unknown; never a placeholder guess. The service measures the real rate
	 * over the first frames after each open and reports that to apps.
	 */
	float max_frame_rate;
	//! @ref xrt_plugin_stereo_camera_format the plug-in decodes to.
	uint32_t native_format;

	/*
	 * Appended (#1961), gated by @ref struct_size: write it only when
	 * struct_size covers it. Announced by
	 * @ref XRT_PLUGIN_STEREO_CAMERA_INFO_HAS_MONITOR_ID.
	 */

	/*!
	 * The screen this camera belongs to: the @ref
	 * xrt_display_descriptor::monitor_id of the display it is built into or
	 * mounted on, as this plug-in claimed it. 0 = unknown or not attached to
	 * a display. Apps see it as XrStereoCameraDisplayDXR::displayId.
	 */
	uint64_t monitor_id;

	/*
	 * Appended (XR_DXR_stereo_camera v7), gated by @ref struct_size like
	 * monitor_id. Announced by
	 * @ref XRT_PLUGIN_STEREO_CAMERA_INFO_HAS_FRAME_ORIENTATION.
	 */

	/*!
	 * @ref xrt_plugin_stereo_camera_frame_orientation of the delivered frame;
	 * 0 (UNKNOWN) when the plug-in does not know. Apps see it as
	 * XrStereoCameraOrientationDXR::frameOrientationDegrees.
	 */
	uint32_t frame_orientation;
};

//! Where a calibration's numbers come from. Values equal XrStereoCameraCalibrationSourceDXR.
enum xrt_plugin_stereo_camera_calibration_source
{
	//! Not known, or not reported (also every plug-in built before the field).
	XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_UNKNOWN = 0,
	//! Written once at manufacture (a factory block stored on the device).
	XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_FACTORY = 1,
	//! Measured later on this unit (a calibration tool, a served per-unit record).
	XRT_PLUGIN_STEREO_CAMERA_CALIBRATION_SOURCE_MEASURED = 2,
};

/*!
 * RAW calibration of ONE camera — the device behind that camera index (its
 * device_identity), never "the first calibration on the machine" and never
 * another device's. The runtime sets @ref struct_size and zero-fills the rest;
 * the plug-in must not write past it (copy min(struct_size, its own sizeof)).
 */
struct xrt_plugin_stereo_camera_calibration
{
	uint32_t struct_size;
	//! Per eye, pixels.
	uint32_t image_width;
	uint32_t image_height;
	//! Per eye: fx fy cx cy, pixels.
	double k[2][4];
	//! @ref xrt_plugin_stereo_camera_distortion.
	uint32_t distortion_model;
	double distortion[2][8];
	double rotation_right_from_left[3][3];
	double translation_right_from_left_mm[3];

	/*
	 * Appended (XR_DXR_stereo_camera v8), gated by @ref struct_size. A plug-in
	 * built before it copies only the fields above, so the runtime's zero
	 * fill reads UNKNOWN. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CALIB_SOURCE.
	 */

	/*!
	 * @ref xrt_plugin_stereo_camera_calibration_source of these numbers. A
	 * change of it is a change of calibration: the plug-in moves
	 * xrt_plugin_iface::stereo_camera_get_calibration_generation, and the
	 * runtime re-reads it with the numbers. Apps see it as
	 * XrStereoCameraCalibrationDXR::source.
	 */
	uint32_t source;
};

/*!
 * One frame handed to the runtime. Planes stay valid until
 * stereo_camera_release_frame. Always ONE side-by-side image, left eye left.
 */
struct xrt_plugin_stereo_camera_frame
{
	//! Monotonic per open, from 1.
	uint64_t sequence;
	//! os_monotonic_get_ns() domain.
	int64_t time_ns;
	//! true = sensor/exposure time; false = arrival time in the plug-in.
	bool time_is_exposure;
	//! Full SBS extent (2 * eye_width x eye_height).
	uint32_t width;
	uint32_t height;
	//! @ref xrt_plugin_stereo_camera_format.
	uint32_t format;
	const uint8_t *planes[2];
	uint32_t pitches[2];
};

//! Opaque plug-in-owned open camera.
struct xrt_plugin_stereo_camera;

/*
 *
 * Stereo camera v9 GPU frames (XR_DXR_stereo_camera spec v9 §5.10, §9c).
 *
 */

//! @ref xrt_plugin_stereo_camera_gpu_caps::flags: the camera can deliver GPU frames
//! (@ref xrt_plugin_iface::stereo_camera_set_delivery with
//! XRT_PLUGIN_STEREO_CAMERA_DELIVERY_GPU).
#define XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS (1u << 0)
//! Caps and per-frame flag: the buffers can be locked for CPU reads
//! (AHardwareBuffer_lock with a CPU read usage), so CPU consumers can be served
//! from them alongside.
#define XRT_PLUGIN_STEREO_CAMERA_GPU_CPU_MAPPABLE (1u << 1)
//! Caps flag, tracking-shared cameras only: GPU delivery keeps the tracking feed
//! at its rate. A tracking-shared camera advertises XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS
//! only together with this bit.
#define XRT_PLUGIN_STEREO_CAMERA_GPU_KEEPS_TRACKING (1u << 2)

/*!
 * What GPU delivery camera @p index offers (@ref
 * xrt_plugin_iface::stereo_camera_get_gpu_caps). The runtime sets @ref
 * struct_size and zero-fills; a plug-in writes only what its own struct_size
 * covers.
 */
struct xrt_plugin_stereo_camera_gpu_caps
{
	uint32_t struct_size;
	//! XRT_PLUGIN_STEREO_CAMERA_GPU_* bits; 0 = no GPU delivery for this camera.
	uint32_t flags;
	/*!
	 * Taken GPU frames the runtime may hold at once (taken and not yet given
	 * back with @ref xrt_plugin_iface::stereo_camera_release_gpu_frame)
	 * without the source running out of buffers for new captures. The runtime
	 * keeps its holding at or under it: every client grant is sized against
	 * it (spec §5.10.3). One grant needs maxHeld (2) + 2 frames behind client
	 * release fences + 1 pending + 1 on the camera thread = 6, and 7 with
	 * XRT_PLUGIN_STEREO_CAMERA_GPU_CPU_MAPPABLE (the refinement's read). 0 with
	 * XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS = treated as no GPU delivery.
	 */
	uint32_t max_frames_out;
	uint32_t reserved;
};

//! @ref xrt_plugin_iface::stereo_camera_set_delivery @p delivery values.
enum xrt_plugin_stereo_camera_delivery
{
	//! What every camera opens in: frames carry pixels (v8 behaviour).
	XRT_PLUGIN_STEREO_CAMERA_DELIVERY_CPU = 0,
	//! Frames are XRT_PLUGIN_STEREO_CAMERA_FORMAT_GPU_PAIR; take each one's buffers.
	XRT_PLUGIN_STEREO_CAMERA_DELIVERY_GPU = 1,
};

//! @ref xrt_plugin_iface::stereo_camera_set_delivery @p flags: retire every
//! buffer handed out so far (no capture is issued into one of them again) and
//! deliver later frames in fresh buffers.
#define XRT_PLUGIN_STEREO_CAMERA_DELIVERY_NEW_BUFFER_SET (1u << 0)

/*!
 * One GPU frame (@ref xrt_plugin_iface::stereo_camera_take_gpu_frame). The
 * runtime sets @ref struct_size and zero-fills. Fixed-width members only, the
 * same layout on every 64-bit target (112 bytes; `tests_stereo_camera` pins it).
 */
struct xrt_plugin_stereo_camera_gpu_frame
{
	uint32_t struct_size;
	//! XRT_PLUGIN_STEREO_CAMERA_GPU_CPU_MAPPABLE when this frame's buffers can be locked for CPU reads.
	uint32_t flags;
	/*!
	 * Per eye (0 = left), the platform's buffer object: AHardwareBuffer * on
	 * Android (no other platform delivers GPU frames yet). The plug-in's own
	 * reference, valid until this frame's release_gpu_frame. Read-only for
	 * the runtime and every client.
	 */
	void *buffer[2];
	//! Unique and stable per buffer for its set's life; never 0.
	uint64_t buffer_id[2];
	//! Changes whenever the buffers change (a mode switch, NEW_BUFFER_SET, a reopen); never 0.
	uint64_t buffer_set;
	//! Per eye: x, y, width, height of the eye's picture in buffer pixels, before the turn.
	uint32_t eye_rect[2][4];
	//! Clockwise degrees (0, 90, 180, 270) CPU delivery would turn each cropped eye by when packing.
	uint32_t eye_rotation;
	//! Per eye: a sync_file that signals when the buffer's contents are complete,
	//! ownership to the runtime; -1 = complete now.
	int32_t acquire_fence[2];
	//! XrStereoCameraYcbcrModelDXR value the samples are encoded in; 0 = unknown.
	uint32_t ycbcr_model;
	//! XrStereoCameraYcbcrRangeDXR value; 0 = unknown.
	uint32_t ycbcr_range;
	uint32_t reserved;
	//! Names this frame in release_gpu_frame; unique per open camera.
	uint64_t token;
};

/*
 *
 * Stereo camera v8 (XR_DXR_stereo_camera spec v8 §5.5-§5.7, §9b): capture
 * modes, controls + per-frame capture state, stills. All optional, each an
 * appended xrt_plugin_iface slot (ADR-020). Every call that takes a
 * `struct xrt_plugin_stereo_camera *` is made from that camera's ONE
 * runtime-owned camera thread (the one that calls wait_frame), never
 * concurrently with wait_frame — a plug-in needs no lock of its own for them.
 *
 */

//! @ref xrt_plugin_stereo_camera_mode::flags (index 0 is the default mode, implicitly).
#define XRT_PLUGIN_STEREO_CAMERA_MODE_STREAM (1u << 1) //!< a stream may run it
#define XRT_PLUGIN_STEREO_CAMERA_MODE_STILL (1u << 2)  //!< a still may be taken at this size

/*!
 * One capture mode. The runtime sets @ref struct_size; the plug-in must not
 * write past it. Mode 0 MUST be the default — its eye size equal to
 * xrt_plugin_stereo_camera_info::eye_width / eye_height — or the runtime
 * ignores the list. Every mode has the default's HORIZONTAL field of view about
 * the same optical axis and square pixels; its vertical extent may differ (a
 * centred vertical crop or extension of the default, e.g. the full 4:3 sensor
 * beside a 16:9 default cut from it). The one RAW calibration (of the default)
 * then describes every mode: s = w / w_default, f' = f s, cx' = (cx + 1/2) s - 1/2,
 * cy' = (cy + 1/2 - h_default / 2) s + h / 2 - 1/2, distortion unchanged. The
 * runtime drops a mode whose relative height is outside [1/2, 2] of the
 * default's or whose derived principal point falls outside its frame. Frames
 * of a mode are 2 * eye_width x eye_height SBS.
 */
struct xrt_plugin_stereo_camera_mode
{
	uint32_t struct_size;
	uint32_t eye_width;
	uint32_t eye_height;
	//! Highest rate of the mode, Hz, ONLY if known; 0 = not known yet (a mode the
	//! source has not run — do not copy a HAL table you cannot trust) and a
	//! still-only size. The runtime measures each mode once it runs.
	float max_frame_rate;
	//! XRT_PLUGIN_STEREO_CAMERA_MODE_* bits.
	uint32_t flags;
};

//! Bits of @ref xrt_plugin_stereo_camera_control_caps::supported_controls and
//! @ref xrt_plugin_stereo_camera_controls::valid_controls (= XrStereoCameraControlFlagsDXR).
#define XRT_PLUGIN_STEREO_CAMERA_CONTROL_FOCUS_MODE (1u << 0)
#define XRT_PLUGIN_STEREO_CAMERA_CONTROL_FOCUS_DISTANCE (1u << 1)
#define XRT_PLUGIN_STEREO_CAMERA_CONTROL_METERING_POINT (1u << 2)
#define XRT_PLUGIN_STEREO_CAMERA_CONTROL_EXPOSURE_COMPENSATION (1u << 3)

//! Focus modes (values equal XrStereoCameraFocusModeDXR).
enum xrt_plugin_stereo_camera_focus_mode
{
	XRT_PLUGIN_STEREO_CAMERA_FOCUS_CONTINUOUS_AUTO = 1,
	XRT_PLUGIN_STEREO_CAMERA_FOCUS_AUTO_ONCE = 2, //!< search once at the metering point, then hold
	XRT_PLUGIN_STEREO_CAMERA_FOCUS_MANUAL = 3,
	XRT_PLUGIN_STEREO_CAMERA_FOCUS_LOCKED = 4,
};

//! Values equal XrStereoCameraFocusCalibrationDXR (Camera2 LENS_INFO_FOCUS_DISTANCE_CALIBRATION).
enum xrt_plugin_stereo_camera_focus_calibration
{
	XRT_PLUGIN_STEREO_CAMERA_FOCUS_UNCALIBRATED = 0,
	XRT_PLUGIN_STEREO_CAMERA_FOCUS_APPROXIMATE = 1,
	XRT_PLUGIN_STEREO_CAMERA_FOCUS_CALIBRATED = 2,
};

/*!
 * What one camera can be told (no open needed). The runtime sets
 * @ref struct_size and zero-fills the rest; the plug-in must not write past it.
 */
struct xrt_plugin_stereo_camera_control_caps
{
	uint32_t struct_size;
	//! XRT_PLUGIN_STEREO_CAMERA_CONTROL_* bits; 0 = no controls.
	uint32_t supported_controls;
	//! Bit (1 << xrt_plugin_stereo_camera_focus_mode) per supported focus mode.
	uint32_t supported_focus_modes;
	//! Nearest focus, dioptres; 0 = fixed focus.
	float min_focus_distance_diopters;
	//! @ref xrt_plugin_stereo_camera_focus_calibration.
	uint32_t focus_distance_calibration;
	//! Exposure compensation range and step, EV; step 0 = none.
	float exposure_compensation_min_ev;
	float exposure_compensation_max_ev;
	float exposure_compensation_step_ev;

	/*
	 * Appended (XR_DXR_stereo_camera v8, after the Leia Android source), gated by
	 * @ref struct_size; announced by XRT_PLUGIN_STEREO_CAMERA_CONTROL_CAPS_HAS_DEFAULT_FOCUS.
	 * A plug-in that does not write them reads as UNKNOWN.
	 */

	//! @ref xrt_plugin_stereo_camera_default_focus: what the source does with no focus control set.
	uint32_t default_focus;
	//! With XRT_PLUGIN_STEREO_CAMERA_DEFAULT_FOCUS_FIXED: the distance it holds, dioptres (0 = infinity).
	float default_focus_distance_diopters;
};

//! @ref xrt_plugin_stereo_camera_control_caps::default_focus. 0 = UNKNOWN on purpose.
enum xrt_plugin_stereo_camera_default_focus
{
	XRT_PLUGIN_STEREO_CAMERA_DEFAULT_FOCUS_UNKNOWN = 0,
	//! The source holds a fixed distance (a multi-lens source whose own AF cannot drive a pair).
	XRT_PLUGIN_STEREO_CAMERA_DEFAULT_FOCUS_FIXED = 1,
	//! The source focuses by itself.
	XRT_PLUGIN_STEREO_CAMERA_DEFAULT_FOCUS_AUTO = 2,
};

//! Defined when xrt_plugin_stereo_camera_control_caps carries default_focus / default_focus_distance_diopters.
#define XRT_PLUGIN_STEREO_CAMERA_CONTROL_CAPS_HAS_DEFAULT_FOCUS 1

/*!
 * The WHOLE control state the runtime wants (it merges the app's partial
 * updates; the plug-in never sees a partial one). A field whose bit is clear
 * in @ref valid_controls is "the source's own default" — valid_controls == 0
 * (the hold was released) = back to the source's defaults entirely.
 */
struct xrt_plugin_stereo_camera_controls
{
	uint32_t struct_size;
	uint32_t valid_controls;
	uint32_t focus_mode; //!< @ref xrt_plugin_stereo_camera_focus_mode
	//! Bumped each time the app sets AUTO_ONCE: start a NEW search when it changes.
	uint32_t focus_trigger;
	float focus_distance_diopters; //!< MANUAL, 0 = infinity .. caps' minimum
	//! Metering / focus point normalised in the LEFT eye of the RAW frame the
	//! plug-in delivers (the runtime maps the app's rectified point back).
	float metering_x, metering_y;
	float exposure_compensation_ev; //!< within the caps' range, on its step
};

//! @ref xrt_plugin_stereo_camera_capture_result::valid_fields (= XrStereoCameraCaptureResultFlagsDXR).
#define XRT_PLUGIN_STEREO_CAMERA_RESULT_FOCUS_DISTANCE (1u << 0)
#define XRT_PLUGIN_STEREO_CAMERA_RESULT_FOCUS_STATE (1u << 1)
#define XRT_PLUGIN_STEREO_CAMERA_RESULT_EXPOSURE_TIME (1u << 2)
#define XRT_PLUGIN_STEREO_CAMERA_RESULT_SENSITIVITY (1u << 3)
//! Only when the source stamps EACH lens itself; a HAL that stamps both identically leaves it clear.
#define XRT_PLUGIN_STEREO_CAMERA_RESULT_EYE_TIMES (1u << 4)

//! Values equal XrStereoCameraFocusStateDXR.
enum xrt_plugin_stereo_camera_focus_state
{
	XRT_PLUGIN_STEREO_CAMERA_FOCUS_STATE_UNKNOWN = 0,
	XRT_PLUGIN_STEREO_CAMERA_FOCUS_STATE_SEARCHING = 1,
	XRT_PLUGIN_STEREO_CAMERA_FOCUS_STATE_LOCKED = 2,
	XRT_PLUGIN_STEREO_CAMERA_FOCUS_STATE_FIXED = 3,
	XRT_PLUGIN_STEREO_CAMERA_FOCUS_STATE_FAILED = 4,
};

/*!
 * The capture state of one frame / still. The runtime sets @ref struct_size
 * and zero-fills the rest; the plug-in fills what it knows and sets the bit.
 */
struct xrt_plugin_stereo_camera_capture_result
{
	uint32_t struct_size;
	uint32_t valid_fields; //!< XRT_PLUGIN_STEREO_CAMERA_RESULT_* bits
	float focus_distance_diopters;
	uint32_t focus_state; //!< @ref xrt_plugin_stereo_camera_focus_state
	int64_t exposure_time_ns;
	uint32_t sensitivity_iso;
	uint32_t reserved;
	int64_t eye_time_ns[2]; //!< start of exposure per eye, os_monotonic_get_ns() domain
};

/*!
 * One still request (@ref xrt_plugin_iface::stereo_camera_request_still).
 */
struct xrt_plugin_stereo_camera_still_request
{
	uint32_t struct_size;
	//! Per eye: a mode this camera listed with XRT_PLUGIN_STEREO_CAMERA_MODE_STILL.
	uint32_t eye_width;
	uint32_t eye_height;
	uint32_t reserved;
	//! The runtime's id (logs only).
	uint64_t request_id;
};

//! Result of @ref xrt_plugin_iface::stereo_camera_poll_still.
enum xrt_plugin_stereo_camera_still_poll
{
	XRT_PLUGIN_STEREO_CAMERA_STILL_NONE = 0,   //!< nothing yet
	XRT_PLUGIN_STEREO_CAMERA_STILL_READY = 1,  //!< @p out holds it; call stereo_camera_release_still
	XRT_PLUGIN_STEREO_CAMERA_STILL_FAILED = 2, //!< the request is over, no still (refused / failed)
};

/*!
 * A captured still: ONE side-by-side RAW pair, left eye left, in the plug-in's
 * native format (the runtime rectifies and converts). Planes stay valid until
 * stereo_camera_release_still. The runtime sets @ref struct_size.
 */
struct xrt_plugin_stereo_camera_still
{
	uint32_t struct_size;
	//! Full SBS extent; may be SMALLER than asked (a tracking-shared camera
	//! protecting its tracker), never larger, same field of view.
	uint32_t width;
	uint32_t height;
	uint32_t format; //!< @ref xrt_plugin_stereo_camera_format
	const uint8_t *planes[2];
	uint32_t pitches[2];
	int64_t time_ns; //!< os_monotonic_get_ns() domain
	uint32_t time_is_exposure;
	//! XRT_PLUGIN_STEREO_CAMERA_STILL_* bits (was `reserved`: same offset, same size).
	uint32_t flags;
};

//! @ref xrt_plugin_stereo_camera_still::flags: the pixels were lossy-compressed
//! before the plug-in decoded them (e.g. one JPEG output per lens, where a second
//! YUV output would abort the HAL).
#define XRT_PLUGIN_STEREO_CAMERA_STILL_LOSSY_SOURCE (1u << 0)

//! Defined when xrt_plugin_stereo_camera_still carries @ref xrt_plugin_stereo_camera_still::flags.
#define XRT_PLUGIN_STEREO_CAMERA_STILL_HAS_FLAGS 1

/*
 *
 * Stereo camera per-frame motion (inter-eye capture gap + the rotation over it).
 *
 */

//! @ref xrt_plugin_stereo_camera_frame_motion::flags: @ref
//! xrt_plugin_stereo_camera_frame_motion::gap_ns comes from per-lens capture
//! stamps of this pair.
#define XRT_PLUGIN_STEREO_CAMERA_MOTION_GAP_MEASURED (1u << 0)
//! @ref xrt_plugin_stereo_camera_frame_motion::flags: @ref
//! xrt_plugin_stereo_camera_frame_motion::gap_ns is estimated (e.g. from image
//! motion), not stamped. At most one of GAP_MEASURED / GAP_ESTIMATED is set.
#define XRT_PLUGIN_STEREO_CAMERA_MOTION_GAP_ESTIMATED (1u << 1)
//! @ref xrt_plugin_stereo_camera_frame_motion::flags: @ref
//! xrt_plugin_stereo_camera_frame_motion::late_eye_rotation is valid. Set only
//! together with GAP_MEASURED or GAP_ESTIMATED.
#define XRT_PLUGIN_STEREO_CAMERA_MOTION_ROTATION_VALID (1u << 2)

/*!
 * How the two lenses of ONE delivered pair were captured relative to each other
 * in time, and how the device turned in between (@ref
 * xrt_plugin_iface::stereo_camera_get_frame_motion). The runtime sets @ref
 * struct_size and zero-fills the rest; the plug-in writes only what its own
 * sizeof and @ref struct_size both cover, and sets the flags it means.
 *
 * Runtime-internal: it does NOT travel over IPC and is not part of
 * XR_DXR_stereo_camera. The runtime uses it to undo the depth shift a
 * free-running pair shows under rotation, in the frames it rectifies.
 *
 * **Axis convention.** Every vector here is in the LATE eye's RAW camera
 * frame, the OpenCV pinhole frame of the eye image exactly as the plug-in
 * delivers it (after any crop / turn the plug-in applies, i.e. the image
 * that eye's xrt_plugin_stereo_camera_calibration::k and ::distortion
 * describe, and the frame xrt_plugin_stereo_camera_calibration::
 * rotation_right_from_left maps into / out of): +x along the image rows
 * (towards increasing column), +y down the image columns (towards increasing
 * row), +z forward along the optical axis, right-handed. A ray d = (x, y, 1)
 * projects to pixel (fx x + cx, fy y + cy) before distortion.
 *
 * **Rotation.** Let t_early / t_late be the capture instants of the early /
 * late eye of this pair and d_late the direction, in the late eye's camera
 * frame at t_late, of a static world point. @ref late_eye_rotation is the
 * unit quaternion q (x, y, z, w; w = cos(angle / 2)) whose rotation matrix R
 * gives the direction of the SAME point in the SAME eye's camera frame at
 * t_early:
 *
 *     d_early = R * d_late
 *
 * i.e. R = camera_at_t_early_from_camera_at_t_late — the late eye's own
 * rotation from t_early to t_late (its body angular velocity, in this camera
 * frame, integrated over the gap). Example: the device turns towards +x
 * (rotation about +y by theta) between the two captures; a point at the late
 * image centre was theta to the +x side at t_early, so R = Ry(+theta) and the
 * runtime moves the late eye's picture by about +f tan(theta) pixels in x.
 * Identity (0, 0, 0, 1) when ROTATION_VALID is clear. Translation over the gap
 * is not carried (negligible for the gaps in question).
 *
 * Fixed-width members only, the same layout on every target (48 bytes;
 * `tests_stereo_camera` pins it).
 */
struct xrt_plugin_stereo_camera_frame_motion
{
	uint32_t struct_size;
	//! XRT_PLUGIN_STEREO_CAMERA_MOTION_* bits; 0 = nothing known for this frame.
	uint32_t flags;
	/*!
	 * Capture instant of the RIGHT eye minus the LEFT eye, ns, signed, for THIS
	 * delivered pair (after the plug-in's own pairing of the two lenses'
	 * frames). Same instant per eye as the plug-in uses for
	 * xrt_plugin_stereo_camera_capture_result::eye_time_ns (start of exposure,
	 * or a consistent per-eye reference point). Valid with GAP_MEASURED or
	 * GAP_ESTIMATED.
	 */
	int64_t gap_ns;
	//! One-sigma uncertainty of @ref gap_ns, ns; 0 = not known.
	int64_t gap_sigma_ns;
	//! The eye captured later: 0 = left, 1 = right. Must agree with the sign
	//! of @ref gap_ns (right later = gap_ns > 0); either eye when gap_ns == 0.
	uint32_t late_eye;
	//! Unit quaternion x, y, z, w; see the struct's rotation convention.
	float late_eye_rotation[4];
	uint32_t reserved;
};

//! Bytes per id of @ref xrt_plugin_iface::get_claimed_cameras (NUL included).
#define XRT_PLUGIN_CLAIMED_CAMERA_ID_MAX 256
//! Ids the runtime asks @ref xrt_plugin_iface::get_claimed_cameras for at most.
#define XRT_PLUGIN_CLAIMED_CAMERAS_MAX 8


/*!
 * @name Per-screen vendor status (ADR-051 D2)
 *
 * The vendor summary cell the display dashboard shows for each screen a
 * plug-in claimed, filled by @ref xrt_plugin_iface::get_screen_status. The
 * runtime shows these values and strings; it never learns what they mean for
 * a given vendor. Enum values are stable ABI (appended only).
 * @{
 */

//! @ref xrt_plugin_screen_status::tracker — the screen's eye tracker.
enum xrt_plugin_tracker_state
{
	//! The screen has no tracker (or the plug-in does not know of one).
	XRT_PLUGIN_TRACKER_STATE_NONE = 0,
	//! A tracker exists and is stopped (nobody asked for it).
	XRT_PLUGIN_TRACKER_STATE_OFF = 1,
	//! The tracker is starting (camera warming up).
	XRT_PLUGIN_TRACKER_STATE_STARTING = 2,
	//! The tracker is running and delivering.
	XRT_PLUGIN_TRACKER_STATE_RUNNING = 3,
	//! The tracker should be running and is not (lost, failed, unplugged).
	XRT_PLUGIN_TRACKER_STATE_DOWN = 4,
	//! The vendor cannot report a tracker state for this screen.
	XRT_PLUGIN_TRACKER_STATE_UNSUPPORTED = 5,
};

//! @ref xrt_plugin_screen_status::lens — the screen's optical state.
enum xrt_plugin_lens_state
{
	XRT_PLUGIN_LENS_STATE_2D = 0,
	XRT_PLUGIN_LENS_STATE_3D = 1,
	XRT_PLUGIN_LENS_STATE_UNKNOWN = 2,
};

//! @ref xrt_plugin_screen_warning::level values.
enum xrt_plugin_screen_warning_level
{
	XRT_PLUGIN_SCREEN_WARNING_LEVEL_INFO = 0,
	XRT_PLUGIN_SCREEN_WARNING_LEVEL_WARN = 1,
	XRT_PLUGIN_SCREEN_WARNING_LEVEL_CRITICAL = 2,
};

//! Current @ref xrt_plugin_screen_status::version.
#define XRT_PLUGIN_SCREEN_STATUS_VERSION 1
//! Capacity of @ref xrt_plugin_screen_status::warnings.
#define XRT_PLUGIN_SCREEN_STATUS_MAX_WARNINGS 8

//! One vendor warning about a screen, shown verbatim (never parsed).
struct xrt_plugin_screen_warning
{
	//! Stable machine code, e.g. "TRACKER_DOWN". UTF-8, NUL-terminated.
	char code[32];
	//! @ref xrt_plugin_screen_warning_level value.
	uint8_t level;
	//! One user-facing sentence. UTF-8, NUL-terminated, truncated to fit.
	char text[96];
};

/*!
 * Out-param of @ref xrt_plugin_iface::get_screen_status. The caller sets
 * @ref struct_size and zero-fills the rest before the call; the plug-in MUST
 * NOT write past `struct_size`. Grows only by appending (and bumping
 * @ref version); no ABI bump.
 */
struct xrt_plugin_screen_status
{
	//! `sizeof(struct xrt_plugin_screen_status)` as the CALLER knows it.
	uint32_t struct_size;
	//! @ref XRT_PLUGIN_SCREEN_STATUS_VERSION the plug-in filled.
	uint32_t version;
	//! Moves whenever anything below may have changed; a poller skips a screen
	//! whose counter did not move. Bumped on the vendor's own device /
	//! topology events, never by polling the hardware.
	uint64_t change_counter;
	//! The vendor platform is up for this screen.
	bool ready;
	//! The vendor positively identified this screen as its hardware.
	bool verified;
	//! A valid calibration exists for this screen (vendor-defined meaning).
	bool calibrated;
	enum xrt_plugin_tracker_state tracker;
	enum xrt_plugin_lens_state lens;
	//! Vendor model name, UTF-8, "" = unknown.
	char model[32];
	//! Vendor serial, UTF-8, "" = unknown.
	char serial[32];
	//! Valid entries in @ref warnings (<= XRT_PLUGIN_SCREEN_STATUS_MAX_WARNINGS).
	uint32_t warning_count;
	struct xrt_plugin_screen_warning warnings[XRT_PLUGIN_SCREEN_STATUS_MAX_WARNINGS];
	/*!
	 * Command line that opens the vendor's own dashboard on this screen, with
	 * `{serial}` and `{monitor_id}` placeholders the runtime substitutes, e.g.
	 * `"<exe> --page displays --display {serial}"`. "" = none. The runtime
	 * launches it on request and never parses it.
	 */
	char dashboard_command[160];
};

/*! @} */


/*!
 * The plug-in's vtable. Filled in by the plug-in inside its
 * `xrtPluginNegotiate` implementation and handed back to the runtime via
 * the `out_iface` out-param. Storage is owned by the plug-in; the
 * runtime treats `*out_iface` as a read-only borrow.
 *
 * Forward-compat rules:
 *   - The runtime MUST NOT dereference any field whose offset is at or
 *     past the plug-in's reported `struct_size`.
 *   - New fields are only ever appended at the end. Reordering or
 *     redefining an existing field bumps
 *     @ref XRT_PLUGIN_API_VERSION_CURRENT.
 *
 * Lifetime: must remain valid until `destroy()` is called. After
 * `destroy()`, the runtime stops dereferencing the vtable and the
 * underlying `xrt_plugin_instance`.
 */
struct xrt_plugin_iface
{
	/*!
	 * `sizeof(struct xrt_plugin_iface)` at the plug-in's compile time.
	 * Lets the runtime detect plug-ins built against a newer header
	 * and skip reading past this offset.
	 */
	uint32_t struct_size;

	/*!
	 * Reserved for alignment. Must be 0.
	 */
	uint32_t reserved_0;

	/*!
	 * Short identifier. UTF-8. Matches the registry / manifest `<id>`
	 * subkey used at discovery (e.g. `"leia-sr"`, `"sim-display"`).
	 * Pointer storage owned by the plug-in; must remain valid for the
	 * plug-in instance's lifetime.
	 */
	const char *id;

	/*!
	 * Human-readable display name. UTF-8. Logged at probe.
	 */
	const char *display_name;

	/*!
	 * Optional publisher name. UTF-8. May be NULL.
	 */
	const char *vendor;

	/*!
	 * Optional version string. UTF-8. Logged at probe. May be NULL.
	 */
	const char *version;

	/*!
	 * Does this plug-in want to claim the current system?
	 *
	 * Cheap. May consult the vendor SDK to check for a connected display
	 * etc. Sub-millisecond budget — the runtime calls this on the
	 * `xrCreateInstance` hot path for every registered plug-in until one
	 * succeeds.
	 *
	 * On success: returns `XRT_SUCCESS` and sets `*out_inst` to a
	 * plug-in-defined handle. The runtime owns the lifetime of the
	 * returned instance and frees it via `destroy()`.
	 *
	 * On clean decline: returns `XRT_ERROR_PROBER_NOT_SUPPORTED` —
	 * meaning "no device of this type on this system." The runtime logs
	 * an info-level line and skips to the next registered plug-in.
	 *
	 * Other `XRT_ERROR_*` codes are treated as hard probe failures:
	 * logged at warning level, the plug-in is skipped.
	 */
	xrt_result_t (*probe)(struct xrt_plugin_instance **out_inst);

	/*!
	 * Construct the plug-in's @ref xrt_device — the head/HMD-equivalent
	 * device for the runtime's prober + system-builder. Called only
	 * after a successful `probe()`.
	 *
	 * Ownership of `*out_dev` is transferred to the runtime, which
	 * destroys the device via the usual `xrt_device::destroy` vtable
	 * method.
	 */
	xrt_result_t (*create_device)(struct xrt_plugin_instance *inst,
	                              struct xrt_device **out_dev);

	/*!
	 * Per-graphics-API display-processor factories. `NULL` means the
	 * plug-in does not support that graphics API on this platform.
	 *
	 * At least one of `{create_dp_vk, create_dp_d3d11, create_dp_d3d12,
	 * create_dp_gl, create_dp_metal}` must be non-NULL — the runtime
	 * rejects a plug-in whose probe succeeds but offers no DP factory
	 * (it would have nothing the compositor can drive).
	 *
	 * Each factory's signature is owned by its corresponding header
	 * (`xrt_display_processor_<api>.h`) and is unchanged by this work.
	 *
	 * @{
	 */
	xrt_dp_factory_vk_fn_t create_dp_vk;
	xrt_dp_factory_d3d11_fn_t create_dp_d3d11;
	xrt_dp_factory_d3d12_fn_t create_dp_d3d12;
	xrt_dp_factory_gl_fn_t create_dp_gl;
	xrt_dp_factory_metal_fn_t create_dp_metal;
	/*! @} */

	/*!
	 * Free `inst` and all plug-in-owned resources hanging off it.
	 * Called by the runtime at instance teardown, or after a negotiated
	 * plug-in is superseded by a later registration. After this returns,
	 * the runtime stops dereferencing `inst` and the vtable.
	 */
	void (*destroy)(struct xrt_plugin_instance *inst);

	/*!
	 * Fill in vendor-neutral physical-display info for `xdev` (the
	 * device the plug-in returned from `create_device`). Lets the
	 * runtime populate `xrt_system_compositor_info` without calling
	 * any vendor-specific symbol directly — the headline ADR-019
	 * goal.
	 *
	 * The runtime sets `out_info->struct_size` to its own
	 * `sizeof(struct xrt_plugin_display_info)` before the call; the
	 * plug-in MUST NOT write past that offset.
	 *
	 * Returns `true` if the struct was populated, `false` if the
	 * plug-in could not produce info for this device (e.g. the
	 * vendor SDK declined). On `false`, the runtime keeps the
	 * defaults already in `xsysc->info`.
	 *
	 * Optional. NULL means "no display info available" — the runtime
	 * treats it as if the call returned `false`. Required to be
	 * non-NULL for plug-ins that ship a `create_device`
	 * implementation in v2; required already today for plug-ins
	 * loaded by a runtime built without the legacy in-proc
	 * fallback path.
	 */
	bool (*get_display_info)(struct xrt_plugin_instance *inst,
	                         struct xrt_device *xdev,
	                         struct xrt_plugin_display_info *out_info);

	/*!
	 * Bind an external pose source (typically the qwerty HMD device
	 * driving WASD/mouse camera controls) to the device returned by
	 * `create_device`. Each vendor's driver owns a private cast from
	 * `xrt_device *` back to its container struct; the iface here
	 * lets the runtime invoke that vendor-private binding without
	 * the runtime DLL knowing the vendor's struct layout.
	 *
	 * This was the regression that broke cube-in-shell rendering at
	 * v1.3.4 + iface boundary: the sim-display builder used to call
	 * `sim_display_hmd_set_pose_source` directly on the just-created
	 * head; once `create_device` started returning Leia devices via
	 * the iface, that call corrupted the head's vtable backing
	 * struct. The iface method routes the bind through the plug-in
	 * that owns the device.
	 *
	 * Passing `source = NULL` clears the binding (the device falls
	 * back to its static pose).
	 *
	 * Optional. NULL means the plug-in doesn't support external pose
	 * binding — the caller skips silently.
	 */
	void (*set_pose_source)(struct xrt_plugin_instance *inst,
	                        struct xrt_device *xdev,
	                        struct xrt_device *source);

	/*!
	 * Report which of the supplied monitors this plug-in claims as its
	 * hardware (issue #69 / ADR-015). Turns the binary, system-level
	 * `probe()` into a per-monitor claim list so the runtime can route
	 * monitor→DP for mixed-vendor / force-sim-on-one-monitor setups.
	 *
	 * The runtime passes `display_count` vendor-neutral descriptors (built
	 * from `os_display_edid`) and a `max_claims`-sized output array. The
	 * plug-in writes one @ref xrt_display_claim per monitor it recognizes
	 * (using its own proprietary detection — EDID table match, USB
	 * handshake, etc.) and returns the number written (<= `max_claims`).
	 * Monitors the plug-in does not recognize are simply omitted.
	 *
	 * Each descriptor carries `struct_size`; the plug-in MUST NOT read past
	 * that offset. Cheap — called once at system init, not per-frame.
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * means "no per-display claims": the runtime falls back to treating a
	 * successful binary `probe()` as a single `XRT_DISPLAY_CLAIM_EDID` claim
	 * on the primary monitor (back-compat for single-display plug-ins).
	 */
	uint32_t (*probe_displays)(struct xrt_plugin_instance *inst,
	                           const struct xrt_display_descriptor *displays,
	                           uint32_t display_count,
	                           struct xrt_display_claim *out_claims,
	                           uint32_t max_claims);

	/*!
	 * `sizeof(struct vk_bundle)` as compiled into THIS plug-in — the ABI
	 * fingerprint of the raw `vk_bundle*` that @ref create_dp_vk receives
	 * (#1243). The v5 parity work (#757) made `vk_bundle` invariant across
	 * *feature-detection* configs, but the layout still varies with the
	 * build config (`os_mutex`'s `#ifndef NDEBUG` debug fields — 16 bytes,
	 * exactly two function-pointer slots) and with Vulkan-header-version
	 * gates. A Debug-config plug-in against a Release-config runtime reads
	 * `vkCreateFramebuffer` where it expects `vkCreateRenderPass` and
	 * crashes inside the driver — the cause of every broken v2.14.x
	 * Android release. The loader compares this against its own
	 * `sizeof(struct vk_bundle)` and refuses the VK DP factory on
	 * mismatch: an unwoven session plus an actionable error instead of
	 * memory corruption.
	 *
	 * Set to `(uint32_t)sizeof(struct vk_bundle)`. 0 (or a plug-in whose
	 * `struct_size` predates this field) means "unknown": the loader
	 * refuses the VK factory on Android (every pre-guard pairing there is
	 * the crash class above) and proceeds with a loud warning on desktop
	 * (working Linux pairings must not regress). Appended per ADR-020
	 * (append-only within a major; gated by @ref struct_size).
	 */
	uint32_t vk_bundle_abi_size;

	/*!
	 * `offsetof(struct vk_bundle, vkGetInstanceProcAddr)` — where the
	 * function-pointer table starts, as compiled into THIS plug-in. The
	 * second half of the #1243 fingerprint: `sizeof` alone cannot see two
	 * header-gated members changing in compensating directions (total size
	 * unchanged, table moved). Any shift of the table start — the invariant
	 * that actually breaks — is caught by this field regardless. Same
	 * gating and absent-field semantics as @ref vk_bundle_abi_size.
	 * Set to `(uint32_t)offsetof(struct vk_bundle, vkGetInstanceProcAddr)`.
	 */
	uint32_t vk_bundle_fn_table_offset;

	/*!
	 * Create a D3D11 display processor that serves ONLY the 2D→3D lift slots
	 * (ADR-042, XR_DXR_lift) — the explicit "lift-only" factory.
	 *
	 * The runtime's D3D11 service creates exactly one lift DP per process, on
	 * a dedicated device on the service adapter (@p d3d11_context has
	 * ID3D11Multithread protection on), from its lift thread, and never asks
	 * it to weave: no process_atlas, no window (@p window_handle is always
	 * NULL), no mode requests. So the DP returned here must build NO weaver
	 * and open NO tracker session — only what its conversion module needs —
	 * and must fill the lift_* slots of @ref xrt_display_processor_d3d11
	 * (XRT_DP_D3D11_HAS_LIFT). Same signature as @ref create_dp_d3d11.
	 *
	 * Why a separate factory rather than reusing the weaving DP: a conversion
	 * blocks for tens of ms (seconds for GAUSSIANS), and the weaving DP is
	 * driven on the service's one shared immediate context under the render
	 * lock and is recreated on presenter / focus changes. Running lift on it
	 * would stall every weave for the length of a conversion.
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field) ⟹
	 * the runtime falls back to @ref create_dp_d3d11 with a NULL window and, if
	 * that DP carries no lift slots, destroys it at once. Appended per ADR-020
	 * (append-only within a major; gated by @ref struct_size; no
	 * XRT_PLUGIN_API_VERSION_CURRENT bump).
	 */
	xrt_dp_factory_d3d11_fn_t create_dp_d3d11_lift;

	/*!
	 * Report the plug-in's generic platform state (ADR-045): whether the
	 * vendor platform it drives is installed, running, and has its display
	 * attached — plus a short vendor-written hint for the user.
	 *
	 * **Callable before `probe()` succeeds, and without an instance.** The
	 * loader calls it right after a successful negotiation and before
	 * `probe()`, so a plug-in that is about to decline can still say why;
	 * it calls it again on every re-probe, and the runtime's diagnostics
	 * (`displayxr-cli`, the service tray) call it at any time afterwards,
	 * including while the plug-in is the active one. The answer is
	 * therefore about the plug-in's process-wide view of its platform, not
	 * about one instance.
	 *
	 * Contract:
	 *   - Cheap and non-blocking: presence checks only (a registry value, a
	 *     named object, an EDID table lookup). MUST return within the same
	 *     ~100 ms budget as `probe()` and MUST NOT wait for the vendor
	 *     platform to become ready. Thread-safe: may be called from any
	 *     thread, concurrently with the plug-in's other entry points.
	 *   - The runtime sets `out_status->struct_size` to its own
	 *     `sizeof(struct xrt_plugin_platform_status)` and zero-fills the
	 *     rest before the call; the plug-in MUST NOT write past that offset.
	 *   - Returns `true` if `out_status` was filled. `false` (or a NULL
	 *     slot, or a plug-in whose `struct_size` predates this field) means
	 *     "not reported": the runtime records
	 *     @ref XRT_PLUGIN_PLATFORM_STATE_UNKNOWN and carries on exactly as
	 *     before — the state is advisory and never gates loading.
	 *
	 * The runtime never interprets the hint; it only displays it. It does
	 * interpret the state and @ref XRT_PLUGIN_PLATFORM_FLAG_FALLBACK, and
	 * only generically (selection never re-routes away from an active
	 * non-fallback plug-in — "no live swap", ADR-045).
	 *
	 * Optional. Appended per ADR-020 (append-only within a major; gated by
	 * @ref struct_size; no XRT_PLUGIN_API_VERSION_CURRENT bump).
	 */
	bool (*get_platform_state)(struct xrt_plugin_platform_status *out_status);

	/*!
	 * @name Stereo camera source (ADR-043, XR_DXR_stereo_camera)
	 *
	 * Optional, all-or-nothing: the runtime uses the camera slots only when
	 * @ref struct_size covers @ref stereo_camera_close and every one of them
	 * is non-NULL. Appended per ADR-020 (append-only within a major; gated by
	 * @ref struct_size; no XRT_PLUGIN_API_VERSION_CURRENT bump) AFTER
	 * @ref get_platform_state (ADR-045), the last member before this block.
	 * Announced by @ref XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA.
	 *
	 * Threading: enumerate / get_calibration are cheap and callable from any
	 * thread. wait_frame / release_frame are called from ONE runtime-owned
	 * camera thread per open camera. Nothing throws across this boundary.
	 * @{
	 */

	/*!
	 * Fill up to @p capacity entries of @p out (each with struct_size preset
	 * by the runtime) and return the number of cameras. @p capacity 0 / NULL
	 * @p out = count query. Stable indices for the plug-in instance's life.
	 *
	 * Called again during the plug-in's life (#1961): on a client's enumerate
	 * (at most once a second) and every ~2 s while a client listens for
	 * camera events — so keep it cheap and quiet (log only when the set
	 * changes). The runtime keys cameras by device_identity: a device that
	 * appears may be appended at any time; one the plug-in stops listing is
	 * reported UNAVAILABLE and never opened (keeping a gone device's entry at
	 * its index, as an append-only registry does, is equally fine — its open
	 * just waits / fails). Never move an identity to another index while it
	 * is listed, and never give one index to another device.
	 */
	uint32_t (*stereo_camera_enumerate)(struct xrt_plugin_instance *inst,
	                                    uint32_t capacity,
	                                    struct xrt_plugin_stereo_camera_info *out);

	/*!
	 * RAW calibration of camera @p index — of THAT camera's device (its
	 * device_identity), not of whichever device is active. Return
	 * XRT_ERROR_FEATURE_NOT_SUPPORTED when it cannot be resolved — the camera
	 * must then not report XRT_PLUGIN_STEREO_CAMERA_CALIBRATED.
	 */
	xrt_result_t (*stereo_camera_get_calibration)(struct xrt_plugin_instance *inst,
	                                              uint32_t index,
	                                              struct xrt_plugin_stereo_camera_calibration *out);

	/*!
	 * Open camera @p index. Doubles as a tracker keep-alive: while any camera
	 * is open, a SHARED_WITH_EYE_TRACKING source keeps its tracker running.
	 * Must never open / reconfigure / re-time the device away from the tracker.
	 */
	xrt_result_t (*stereo_camera_open)(struct xrt_plugin_instance *inst,
	                                   uint32_t index,
	                                   struct xrt_plugin_stereo_camera **out_cam);

	/*!
	 * Block up to @p timeout_ns for the next frame. Returns an @ref
	 * xrt_plugin_stereo_camera_wait. On OK the frame's planes stay valid until
	 * @ref stereo_camera_release_frame. Must not wait on a wake object shared
	 * with other readers of the vendor channel (poll it instead; ADR-043).
	 */
	uint32_t (*stereo_camera_wait_frame)(struct xrt_plugin_stereo_camera *cam,
	                                     int64_t timeout_ns,
	                                     struct xrt_plugin_stereo_camera_frame *out);

	//! Release the frame of the last OK wait_frame.
	void (*stereo_camera_release_frame)(struct xrt_plugin_stereo_camera *cam);

	//! Close; drops the keep-alive when it was the last open camera.
	void (*stereo_camera_close)(struct xrt_plugin_stereo_camera *cam);

	/*! @} */

	/*!
	 * Report the display info of ONE monitor this plug-in won in the
	 * per-monitor registry (multi-screen M1, `XR_DXR_display_info` v22
	 * `xrEnumerateDisplaysDXR`). Same out struct and the same field meanings
	 * as @ref get_display_info, but keyed by the monitor instead of the head
	 * device: physical size, nominal viewer (display-centred, metres), native
	 * pixels, recommended view scale (0 = let the runtime derive), desktop
	 * origin, eye-tracking modes supported/default for THAT monitor.
	 *
	 * Contract:
	 *   - @p display is the descriptor the runtime built for this monitor
	 *     (the one `probe_displays` saw). @p physical carries what the
	 *     descriptor does not (EDID millimetres, the connector's device
	 *     mode); it may be NULL, and its fields are 0 when unknown.
	 *   - The runtime sets `out_info->struct_size` and zero-fills the rest;
	 *     the plug-in MUST NOT write past `struct_size`.
	 *   - Cheap and non-blocking (it runs on `xrEnumerateDisplaysDXR` and in
	 *     diagnostics), callable from any thread, with @p inst NULL for a
	 *     plug-in that has no instance state.
	 *   - Return false for a monitor the plug-in cannot describe; the runtime
	 *     then derives defaults from EDID (no eye tracking, view scale 1).
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * ⟹ the runtime uses @ref get_display_info for the active plug-in's
	 * panel and EDID-derived defaults for every other monitor. Appended per
	 * ADR-020 (append-only within a major; gated by @ref struct_size; no
	 * XRT_PLUGIN_API_VERSION_CURRENT bump) AFTER the stereo camera block.
	 * Announced by @ref XRT_PLUGIN_IFACE_HAS_DISPLAY_INFO_FOR_MONITOR.
	 */
	bool (*get_display_info_for_monitor)(struct xrt_plugin_instance *inst,
	                                     const struct xrt_display_descriptor *display,
	                                     const struct xrt_display_physical *physical,
	                                     struct xrt_plugin_display_info *out_info);

	/*!
	 * Create a Vulkan display processor for ONE screen this plug-in won in
	 * the per-monitor registry (multi-screen M2, ADR-047 D2: a window that
	 * spans several screens is woven per segment by each screen's own DP).
	 *
	 * Same contract as @ref create_dp_vk (`xrt_dp_factory_vk_fn_t`), plus:
	 *   - @p inst is this plug-in's instance (NULL for a plug-in without
	 *     instance state).
	 *   - @p binding names the screen (monitor id, desktop rect, native px,
	 *     mm, serial, vendor display id); never NULL. The DP should answer
	 *     `get_display_dimensions` / `get_display_pixel_info` for THAT screen,
	 *     with `out_screen_left/top` = the binding's desktop origin.
	 *   - @p window_handle is NULL on desktop Linux: a segment DP is
	 *     windowless and gets its phase from `set_present_origin` (ADR-033).
	 *     On Windows (ADR-047 Amendments 2 + 5) it is the session's real HWND
	 *     for the DP of the screen holding the MAJORITY of the window and
	 *     NULL for every other one, exactly as for
	 *     @ref create_dp_d3d11_for_screen (the runtime may also ask for a
	 *     windowless DP for the system-default screen).
	 *   - The compositor calls it with a canvas that is the segment (a
	 *     sub-rect of the target) and a pre-cropped atlas holding exactly that
	 *     segment's views; the DP MUST confine its output — render area,
	 *     viewport AND scissor — to the canvas (multi-screen plan risk 7), and
	 *     must not assume it is the first writer to the target this frame.
	 *   - Several instances may coexist in one process, one per screen.
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * ⟹ the plug-in's screens other than the session's primary one get a
	 * flat 2D view, never a @ref create_dp_vk DP: that DP describes the
	 * plug-in's one panel and is not bound by the canvas / not-first-writer
	 * contract above, so it could wipe the segment woven before it.
	 * Appended per ADR-020 (append-only within a major; gated by
	 * @ref struct_size; no XRT_PLUGIN_API_VERSION_CURRENT bump) after
	 * @ref get_display_info_for_monitor. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_CREATE_DP_FOR_SCREEN.
	 */
	xrt_result_t (*create_dp_vk_for_screen)(struct xrt_plugin_instance *inst,
	                                        void *vk_bundle,
	                                        void *vk_cmd_pool,
	                                        void *window_handle,
	                                        int32_t target_format,
	                                        const struct xrt_screen_binding *binding,
	                                        struct xrt_display_processor **out_xdp);

	/*!
	 * Create a D3D11 display processor for ONE screen this plug-in won in
	 * the per-monitor registry (multi-screen M6, ADR-047 D2 on Windows): the
	 * in-process D3D11 compositor weaves a window that spans several
	 * monitors per segment, each by its own screen's DP, into the one
	 * presented back buffer.
	 *
	 * Same contract as @ref create_dp_d3d11 (`xrt_dp_factory_d3d11_fn_t`),
	 * plus everything @ref create_dp_vk_for_screen promises:
	 *   - @p binding names the screen; never NULL. Vendor DPs resolve it to
	 *     their own display identity (`binding->display_id`, else their
	 *     per-monitor claim) and bind their weaver to THAT display.
	 *   - @p window_handle: the session's real HWND for the DP of the screen
	 *     that holds the MAJORITY of the window (it keeps the vendor's drag
	 *     phase-snap), NULL for every other screen's DP, which is windowless
	 *     and gets its phase from
	 *     @ref xrt_display_processor_d3d11::set_present_origin plus the
	 *     canvas offset. A DP must weave with a NULL window.
	 *   - The compositor binds the back buffer, then calls
	 *     @ref xrt_display_processor_d3d11::process_atlas with
	 *     `canvas = the segment` and a pre-cropped atlas holding exactly that
	 *     segment's views; the DP MUST confine its output — viewport AND
	 *     scissor — to the canvas, and must not assume it is the first
	 *     writer to the back buffer this frame.
	 *   - Several instances coexist in one process, one per screen.
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * ⟹ the plug-in's screens other than the session's primary one get a
	 * flat 2D view (never a @ref create_dp_d3d11 DP, for the reason given on
	 * @ref create_dp_vk_for_screen). Appended per ADR-020 (append-only
	 * within a major; gated by @ref struct_size; no
	 * XRT_PLUGIN_API_VERSION_CURRENT bump) after
	 * @ref create_dp_vk_for_screen. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_CREATE_DP_D3D11_FOR_SCREEN.
	 */
	xrt_result_t (*create_dp_d3d11_for_screen)(struct xrt_plugin_instance *inst,
	                                           void *d3d11_device,
	                                           void *d3d11_context,
	                                           void *window_handle,
	                                           const struct xrt_screen_binding *binding,
	                                           struct xrt_display_processor_d3d11 **out_xdp);

	/*!
	 * Create a Metal display processor for ONE screen this plug-in won in
	 * the per-monitor registry (multi-screen on macOS, ADR-047 D2): the
	 * in-process Metal compositor weaves a window that spans several
	 * displays per segment, each by its own screen's DP, into the one
	 * CAMetalLayer drawable.
	 *
	 * Same contract as @ref create_dp_metal (`xrt_dp_factory_metal_fn_t`),
	 * plus everything @ref create_dp_vk_for_screen promises. What a plug-in
	 * implements:
	 *   - @p inst is this plug-in's instance (NULL for a plug-in without
	 *     instance state).
	 *   - @p binding names the screen; never NULL. `desktop_*` is the
	 *     display's `CGDisplayBounds` in top-down POINTS; `native_pixel_*`
	 *     is its current mode in backing px; `desktop_scale` its backing
	 *     scale; `device_name` the CoreGraphics display UUID. Vendor DPs
	 *     resolve it to their own display identity (`binding->display_id`,
	 *     else their per-monitor claim) and bind their weaver to THAT
	 *     display. The DP should answer `get_display_dimensions` /
	 *     `get_display_pixel_info` for that screen.
	 *   - @p window_handle is NULL today: every per-screen DP is windowless
	 *     and gets its phase from
	 *     @ref xrt_display_processor_metal::set_present_origin (backing px
	 *     relative to that display's `CGDisplayBounds` origin, computed by
	 *     the runtime per frame) plus the canvas offset — it must not try to
	 *     derive the origin from a window. The session's own NSView stays
	 *     with the primary screen's @ref create_dp_metal DP. A DP must weave
	 *     with a NULL view.
	 *   - The compositor calls @ref xrt_display_processor_metal::process_atlas
	 *     on the shared command buffer with `canvas = the segment` (drawable
	 *     px) and a pre-cropped atlas holding exactly that segment's views.
	 *     The DP encodes its own render pass, so it MUST confine its output —
	 *     viewport AND scissor rect — to the canvas, and must not assume it
	 *     is the first writer to the target this frame: use
	 *     `MTLLoadActionLoad`, never `MTLLoadActionClear`, on the target.
	 *   - Several instances coexist in one process, one per screen.
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * ⟹ the plug-in's screens other than the session's primary one get a
	 * flat 2D view (never a @ref create_dp_metal DP, for the reason given on
	 * @ref create_dp_vk_for_screen). Appended per ADR-020 (append-only
	 * within a major; gated by @ref struct_size; no
	 * XRT_PLUGIN_API_VERSION_CURRENT bump) after
	 * @ref create_dp_d3d11_for_screen. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_CREATE_DP_METAL_FOR_SCREEN.
	 */
	xrt_result_t (*create_dp_metal_for_screen)(struct xrt_plugin_instance *inst,
	                                           void *metal_device,
	                                           void *command_queue,
	                                           void *window_handle,
	                                           const struct xrt_screen_binding *binding,
	                                           struct xrt_display_processor_metal **out_xdp);

	/*!
	 * Create a D3D12 display processor for ONE screen this plug-in won in
	 * the per-monitor registry (multi-screen M6, ADR-047 D2 on Windows): the
	 * in-process D3D12 compositor weaves a window that spans several
	 * monitors per segment, each by its own screen's DP, into the one
	 * presented back buffer. The D3D12 twin of
	 * @ref create_dp_d3d11_for_screen.
	 *
	 * Same contract as @ref create_dp_d3d12 (`xrt_dp_factory_d3d12_fn_t`),
	 * plus everything @ref create_dp_d3d11_for_screen promises, in D3D12
	 * terms:
	 *   - @p binding names the screen; never NULL.
	 *   - @p window_handle: the session's real HWND for the majority
	 *     screen's DP, NULL for every other screen's DP, which is windowless
	 *     and gets its phase from
	 *     @ref xrt_display_processor_d3d12::set_present_origin plus the
	 *     canvas offset. A DP must weave with a NULL window.
	 *   - The compositor records every segment onto ONE command list:
	 *     @ref xrt_display_processor_d3d12::process_atlas gets
	 *     `canvas = the segment`, a pre-cropped plain 2D atlas holding
	 *     exactly that segment's views (COMMON state, its own SRV
	 *     descriptor), and the shared back buffer. A command list carries no
	 *     state a DP could inherit, so the DP itself MUST confine its output
	 *     — viewport AND scissor — to the canvas, and must not assume it is
	 *     the first writer to the back buffer this frame.
	 *   - Several instances coexist in one process, one per screen.
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * ⟹ the plug-in's screens other than the session's primary one get a
	 * flat 2D view. Appended per ADR-020 (append-only within a major; gated
	 * by @ref struct_size; no XRT_PLUGIN_API_VERSION_CURRENT bump) after
	 * @ref create_dp_metal_for_screen. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_CREATE_DP_D3D12_FOR_SCREEN.
	 */
	xrt_result_t (*create_dp_d3d12_for_screen)(struct xrt_plugin_instance *inst,
	                                           void *d3d12_device,
	                                           void *d3d12_command_queue,
	                                           void *window_handle,
	                                           const struct xrt_screen_binding *binding,
	                                           struct xrt_display_processor_d3d12 **out_xdp);

	/*!
	 * Vendor summary for ONE screen this plug-in claimed (ADR-051 D2): fill
	 * @p out for the monitor @p monitor_id (an
	 * @ref xrt_display_descriptor::monitor_id this plug-in returned a claim
	 * for). The caller sets `out->struct_size` and zero-fills the rest; the
	 * plug-in writes nothing past it and sets `out->version`.
	 *
	 * PASSIVE: this call must not create or touch a tracker, lens, display or
	 * weaver handle, must not create a per-call vendor instance, and must
	 * return in < 20 ms. It may be polled every 2 s by the service and by
	 * diagnostic processes. Bump @ref xrt_plugin_screen_status::change_counter
	 * on the vendor's own device / topology events so a poller can skip an
	 * unchanged screen.
	 *
	 * @p inst may be NULL (a plug-in whose probe keeps no instance state).
	 * Returns XRT_SUCCESS when @p out was filled, an error for a monitor the
	 * plug-in did not claim; the runtime then shows "no vendor status".
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * ⟹ "no vendor status" — never an error. Appended per ADR-020
	 * (append-only within a major; gated by @ref struct_size; no
	 * XRT_PLUGIN_API_VERSION_CURRENT bump) after
	 * @ref create_dp_d3d12_for_screen. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_GET_SCREEN_STATUS.
	 */
	xrt_result_t (*get_screen_status)(struct xrt_plugin_instance *inst,
	                                  uint64_t monitor_id,
	                                  struct xrt_plugin_screen_status *out);

	/*!
	 * Create an OpenGL display processor for ONE screen this plug-in won in
	 * the per-monitor registry (multi-screen M6, ADR-047 D2 on Windows): the
	 * in-process GL compositor weaves a window that spans several monitors
	 * per segment, each by its own screen's DP, into the one window
	 * framebuffer. The GL twin of @ref create_dp_d3d11_for_screen.
	 *
	 * Same contract as @ref create_dp_gl (`xrt_dp_factory_gl_fn_t`) — the
	 * compositor's GL context is CURRENT on the calling thread, and every
	 * later call into the DP happens with that same context current — plus
	 * everything @ref create_dp_d3d11_for_screen promises, in GL terms:
	 *   - @p binding names the screen; never NULL.
	 *   - @p window_handle: the session's real window (HWND) for the screen
	 *     holding the majority of the window, NULL for every other screen's
	 *     DP, which is windowless and gets its phase from
	 *     @ref xrt_display_processor_gl::set_present_origin plus the canvas
	 *     offset. A DP must weave with a NULL window.
	 *   - @ref xrt_display_processor_gl::process_atlas gets
	 *     `canvas = the segment` (window client-area px, TOP-LEFT origin
	 *     like every backend), a pre-cropped `GL_TEXTURE_2D` holding exactly
	 *     that segment's views, and the window framebuffer bound as the draw
	 *     framebuffer with `glViewport` AND `glScissor` (GL_SCISSOR_TEST on)
	 *     already set to the segment — in GL's BOTTOM-left framebuffer
	 *     coordinates, i.e. y = target_height − canvas_y − canvas_height.
	 *     The DP must keep its output inside that rect (do not reset the
	 *     viewport to the whole target, do not disable the scissor) and must
	 *     not assume it is the first writer to the framebuffer this frame.
	 *   - Several instances coexist in one process, one per screen, on ONE
	 *     GL context.
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * ⟹ the plug-in's screens other than the session's primary one get a
	 * flat 2D view. Appended per ADR-020 (append-only within a major; gated
	 * by @ref struct_size; no XRT_PLUGIN_API_VERSION_CURRENT bump) after
	 * @ref get_screen_status. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_CREATE_DP_GL_FOR_SCREEN.
	 */
	xrt_result_t (*create_dp_gl_for_screen)(struct xrt_plugin_instance *inst,
	                                        void *window_handle,
	                                        const struct xrt_screen_binding *binding,
	                                        struct xrt_display_processor_gl **out_xdp);

	/*!
	 * The settings this plug-in reads through
	 * @ref xrt_plugin_host_iface::get_setting (ADR-054 decision 7, the one
	 * options contract), for `displayxr-cli dp options <id>`: key, type,
	 * default and one line of help per setting
	 * (`xrt/xrt_component_settings.h`). Pure, callable from any thread,
	 * with no instance (it is called on a negotiated-only plug-in).
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * declares nothing — the store's keys are still listed. Appended per
	 * ADR-020 (append-only within a major; gated by @ref struct_size; no
	 * XRT_PLUGIN_API_VERSION_CURRENT bump) after
	 * @ref create_dp_gl_for_screen. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_DESCRIBE_SETTINGS.
	 */
	xrt_component_describe_settings_fn_t describe_settings;

	/*!
	 * The capture devices this plug-in's display owns — above all the camera
	 * its EYE TRACKER reads (ADR-043 Amendment 5). The service's own UVC
	 * stereo webcam source (Amendment 4, util/u_stereo_uvc.h) never claims a
	 * device listed here, whatever the user's stereo-cameras.json matches:
	 * the denylist wins over every config entry, explicit VID:PID included.
	 *
	 * Fill up to @p capacity ids (@p out_ids may be NULL when @p capacity is
	 * 0) and return how many the plug-in claims (it may exceed @p capacity;
	 * the extra are dropped). Each id is NUL-terminated, at most
	 * @ref XRT_PLUGIN_CLAIMED_CAMERA_ID_MAX bytes, in the same forms as
	 * @ref xrt_plugin_stereo_camera_info::platform_device_hint:
	 *   - a USB `"vvvv:pppp"` (hex VID:PID) — the preferred form: it names
	 *     every unit of that model and needs no enumeration; or
	 *   - the OS device id (Windows: the device interface / Media Foundation
	 *     symbolic link; Linux: `/dev/videoN`).
	 *
	 * Unlike the stereo camera slots this is a DECLARATION, not a resolution:
	 * list the camera(s) the tracker may use even when none is attached or
	 * the tracker is not running, and every candidate when several could be
	 * it (a denylist does not need the ambiguity rule a hint does).
	 *
	 * Contract: pure and cheap (the service calls it on every camera rescan,
	 * every ~2 s while a client listens); callable from any thread, with
	 * @p inst NULL for a plug-in without instance state; MUST NOT open,
	 * activate or start any capture device.
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * declares nothing; the runtime still refuses its own conservative
	 * built-in list (u_stereo_uvc_builtin_tracker_refusal) and every plug-in
	 * camera's platform_device_hint. Appended per ADR-020 (append-only within
	 * a major; gated by @ref struct_size; no XRT_PLUGIN_API_VERSION_CURRENT
	 * bump) after @ref describe_settings. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_CLAIMED_CAMERAS.
	 */
	uint32_t (*get_claimed_cameras)(struct xrt_plugin_instance *inst,
	                                uint32_t capacity,
	                                char (*out_ids)[XRT_PLUGIN_CLAIMED_CAMERA_ID_MAX]);

	/*!
	 * The display's VIEWER POLICY (ADR-054 §4.1 / N6 Part 2): may the views on
	 * this display follow a viewer measured by someone else — a
	 * viewer-tracking provider (`xrt_tracking_plugin.h`) — when the display
	 * does not track the viewer itself? One of @ref xrt_plugin_viewer_policy:
	 *   - @ref XRT_PLUGIN_VIEWER_POLICY_OWN: the display tracks (or decides)
	 *     the viewer itself; a provider is never used on it.
	 *   - @ref XRT_PLUGIN_VIEWER_POLICY_EXTERNAL_OK: when it does not track
	 *     (`supported_eye_tracking_modes == 0`), the trunk may drive its views
	 *     from the best enabled provider, and composes the advertised
	 *     `XR_DXR_display_info` tracking capability accordingly.
	 *   - @ref XRT_PLUGIN_VIEWER_POLICY_FIXED: never viewer-coupled (an
	 *     N-view panel whose optics supply the parallax); views stay nominal
	 *     whatever providers are installed.
	 * A display that DOES track always wins on its own screen, whatever this
	 * slot says: the trunk never splices a second eye source into a screen
	 * whose weave uses tracked eyes.
	 *
	 * @p display names the monitor (a descriptor the runtime built, as in
	 * @ref get_display_info_for_monitor), or NULL for the plug-in's active
	 * panel. Pure and cheap, any thread, @p inst may be NULL.
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * reads as @ref XRT_PLUGIN_VIEWER_POLICY_FIXED, so no installed display
	 * changes behaviour. An unknown return value reads as FIXED too. Appended
	 * per ADR-020 (append-only within a major; gated by @ref struct_size; no
	 * XRT_PLUGIN_API_VERSION_CURRENT bump) after @ref get_claimed_cameras.
	 * Announced by @ref XRT_PLUGIN_IFACE_HAS_VIEWER_POLICY.
	 */
	uint32_t (*get_viewer_policy)(struct xrt_plugin_instance *inst, const struct xrt_display_descriptor *display);

	/*!
	 * The plug-in's LICENCE STATE (ADR-054 N5, ADR-064 §5; the one contract
	 * every class shares, `xrt/xrt_component_license.h`): `licensed`,
	 * `trial`, `expired` or `unlicensed`, with an optional source
	 * (`hardware` when the connected display entitles the user), an optional
	 * expiry, one line for a human and a purchase URL. Answers from memory,
	 * no instance, any thread; called before `probe()` by the CLI and after a
	 * successful `probe()` by the loader, which is the answer discovery acts
	 * on: a plug-in whose state is `unlicensed` or `expired` is destroyed
	 * and skipped, and discovery falls through to the next candidate exactly
	 * as for a plug-in that declined.
	 *
	 * Any gate behind the answer lives in the plug-in's own binary; the
	 * runtime only acts on the state.
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * has no licence to report: its state reads `not_applicable` and nothing
	 * changes. Appended per ADR-020 (append-only within a major; gated by
	 * @ref struct_size; no XRT_PLUGIN_API_VERSION_CURRENT bump) after
	 * @ref get_viewer_policy. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_GET_LICENSE_STATE.
	 */
	xrt_component_get_license_state_fn_t get_license_state;

	/*!
	 * Hand the plug-in an ACTIVATION TOKEN: a key the user pasted
	 * (`displayxr-cli dp activate <id> <token>`) or the token a vendor's
	 * checkout returned through a deep link. An opaque UTF-8 blob of at most
	 * `XRT_COMPONENT_ACTIVATION_TOKEN_MAX - 1` bytes that the runtime never
	 * interprets, logs or stores. Returns the new licence state, or an error
	 * line (`xrt/xrt_component_license.h`). May block for a few seconds.
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * cannot be activated this way. Appended per ADR-020 (append-only within
	 * a major; gated by @ref struct_size; no XRT_PLUGIN_API_VERSION_CURRENT
	 * bump) after @ref get_license_state. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_ACTIVATE.
	 */
	xrt_component_activate_fn_t activate;

	/*!
	 * Whether the value in force of one of this plug-in's settings takes
	 * effect on this machine (`xrt/xrt_component_settings.h`,
	 * @ref xrt_component_setting_status): APPLIES, NOT_SUPPORTED (with the
	 * value used instead and one sentence why) or RESTART_REQUIRED. Called
	 * by `displayxr-cli dp options <id>` — and so the Dashboard — once per
	 * declared key, on a negotiated-only plug-in (no probe, no instance);
	 * may run a bounded, cached capability probe (≤ ~500 ms per process).
	 * The full contract is on @ref xrt_component_get_setting_status_fn_t.
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field)
	 * reports nothing: every setting reads `unknown` and diagnostics show
	 * the stored value alone, as before. Appended per ADR-020 (append-only
	 * within a major; gated by @ref struct_size; no
	 * XRT_PLUGIN_API_VERSION_CURRENT bump) after @ref activate. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_SETTING_STATUS.
	 */
	xrt_component_get_setting_status_fn_t get_setting_status;

	/*!
	 * The DECLARED rendering-mode list of ONE monitor this plug-in won
	 * (ADR-047 Amendment 10, ADR-066 C1): the per-monitor twin of the head
	 * device's `xrt_device::rendering_modes`, so a screen other than the
	 * head's has its own mode table — its own 3D entries, view counts, tile
	 * grids and view scales — and its own per-screen "3D mode" choice.
	 *
	 * The plug-in fills up to @p capacity entries (at most
	 * `XRT_MAX_RENDERING_MODES`) of @p out_modes in its OWN order, with the
	 * same rules as a device's table: entry 0 is the flat full-screen 2D
	 * entry, the rest are the 3D entries it can show on that monitor, each
	 * with `mode_index` = its position, `view_count`, `view_scale_x/y` (in the
	 * monitor's native axes), `tile_columns/rows`, `hardware_display_3d`,
	 * `mode_name` and `mode_flags` (HAS_TRACKING, 3D_PASSTHROUGH,
	 * START_UP_ONLY, CAN_ROTATE). The runtime computes the pixel fields
	 * (`u_tiling_compute_mode`). @p out_default_3d is the entry the plug-in's
	 * own configuration puts in the 3D slot when the user has made no
	 * per-screen choice (its index, >= 1).
	 *
	 * @p display / @p physical as for @ref get_display_info_for_monitor.
	 * Cheap, any thread, re-callable: the runtime re-asks when the screen
	 * table changes. A display processor made for that monitor through a
	 * `create_dp_*_for_screen` factory is told which entry to draw through
	 * its variant's `set_output_entry` slot (in this numbering).
	 *
	 * Optional. NULL (or a plug-in whose `struct_size` predates this field),
	 * or false, reads the monitor's list as the head device's — today's
	 * behaviour. Appended per ADR-020 (append-only within a major; gated by
	 * @ref struct_size; no XRT_PLUGIN_API_VERSION_CURRENT bump) after
	 * @ref get_setting_status. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_RENDERING_MODES_FOR_MONITOR.
	 */
	bool (*get_rendering_modes_for_monitor)(struct xrt_plugin_instance *inst,
	                                        const struct xrt_display_descriptor *display,
	                                        const struct xrt_display_physical *physical,
	                                        struct xrt_rendering_mode *out_modes,
	                                        uint32_t capacity,
	                                        uint32_t *out_count,
	                                        uint32_t *out_default_3d);

	/*!
	 * @name Stereo camera v8 (XR_DXR_stereo_camera spec v8 §9b)
	 *
	 * Appended per ADR-020 (append-only within a major; gated by
	 * @ref struct_size; no XRT_PLUGIN_API_VERSION_CURRENT bump) after
	 * @ref get_rendering_modes_for_monitor. Each slot is optional on its own: NULL (or a
	 * plug-in whose struct_size predates it) = the feature is absent and
	 * the camera behaves as in v7. Calls taking an open camera run on that
	 * camera's runtime-owned camera thread only (never concurrently with its
	 * wait_frame). Announced by @ref XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_MODES,
	 * @ref XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CONTROLS and
	 * @ref XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_STILL.
	 * @{
	 */

	/*!
	 * The capture modes of camera @p index: fill up to @p capacity entries of
	 * @p out (struct_size preset) and return how many exist. Mode 0 is the
	 * default (= the info's eye size). Pure and cheap, any thread (called at
	 * registration, with the camera closed). A plug-in that lists more than
	 * one STREAM mode must implement @ref stereo_camera_set_mode.
	 */
	uint32_t (*stereo_camera_enumerate_modes)(struct xrt_plugin_instance *inst,
	                                          uint32_t index,
	                                          uint32_t capacity,
	                                          struct xrt_plugin_stereo_camera_mode *out);

	/*!
	 * Switch the OPEN camera to mode @p mode_index (an index of
	 * stereo_camera_enumerate_modes). A camera opens in mode 0; when the
	 * runtime wants another one it calls this right after stereo_camera_open,
	 * before the first wait_frame — so a plug-in should configure its capture
	 * session lazily (on the first wait_frame or this call). A RECONFIGURE,
	 * not a re-open: sequence numbers keep counting; frames may pause for at
	 * most 500 ms. An error = the camera stays in the mode it runs (the
	 * runtime ends the streams that mode cannot serve). A tracking-shared
	 * camera may refuse a mode that would hurt tracking.
	 */
	xrt_result_t (*stereo_camera_set_mode)(struct xrt_plugin_stereo_camera *cam, uint32_t mode_index);

	/*!
	 * What camera @p index can be told (focus, metering, exposure). Pure and
	 * cheap, any thread, camera closed. supported_controls == 0 (or an error)
	 * = no controls.
	 */
	xrt_result_t (*stereo_camera_get_control_caps)(struct xrt_plugin_instance *inst,
	                                               uint32_t index,
	                                               struct xrt_plugin_stereo_camera_control_caps *out);

	/*!
	 * Apply the WHOLE control state @p controls to the OPEN camera (between
	 * two wait_frame calls). Only advertised controls are ever set. Re-sent
	 * after every open while an app holds the controls.
	 */
	xrt_result_t (*stereo_camera_set_controls)(struct xrt_plugin_stereo_camera *cam,
	                                           const struct xrt_plugin_stereo_camera_controls *controls);

	/*!
	 * The capture state of the frame the last wait_frame returned (called
	 * after a WAIT_OK, before stereo_camera_release_frame). XRT_SUCCESS =
	 * @p out filled (struct_size preset, zero-filled; set the valid bits);
	 * anything else = nothing known for this frame.
	 */
	xrt_result_t (*stereo_camera_get_capture_result)(struct xrt_plugin_stereo_camera *cam,
	                                                 struct xrt_plugin_stereo_camera_capture_result *out);

	/*!
	 * Start capturing ONE still at a STILL mode's size (asynchronous: return
	 * at once). At most one request is outstanding per camera. Frames may
	 * pause while the still is taken (at most 1 s) and must resume by
	 * themselves. An error = refused now (the runtime reports it BUSY).
	 */
	xrt_result_t (*stereo_camera_request_still)(struct xrt_plugin_stereo_camera *cam,
	                                            const struct xrt_plugin_stereo_camera_still_request *req);

	/*!
	 * Has the outstanding still arrived? Polled by the camera thread after
	 * every wait_frame while a request is outstanding. Returns an
	 * @ref xrt_plugin_stereo_camera_still_poll; on READY @p out (and, if the
	 * plug-in knows it, @p out_result) are filled — struct_size preset on
	 * both — and stay valid until @ref stereo_camera_release_still.
	 */
	uint32_t (*stereo_camera_poll_still)(struct xrt_plugin_stereo_camera *cam,
	                                     struct xrt_plugin_stereo_camera_still *out,
	                                     struct xrt_plugin_stereo_camera_capture_result *out_result);

	//! Done with the still poll_still returned READY.
	void (*stereo_camera_release_still)(struct xrt_plugin_stereo_camera *cam);

	/*! @} */

	/*!
	 * The calibration generation of camera @p index: a value the plug-in
	 * changes whenever @ref stereo_camera_get_calibration for that index would
	 * now return different numbers — a new calibration SOURCE (a factory block
	 * replaced by a user / served record, a record saved or reset by a
	 * calibration tool) or new values from the same source. Any change of the
	 * value means "re-read"; it need not count up by one.
	 *
	 * The runtime reads it once when it registers the camera (before its
	 * stereo_camera_get_calibration), then on the camera's thread while the
	 * source is open and has delivered (at most every 250 ms). On a change it
	 * re-reads the calibration, rebuilds its rectifier and moves the frames'
	 * calibrationGeneration (XR_DXR_stereo_camera §4): the camera keeps its
	 * id, persistentId, flags, modes and streams. A calibration the rectifier
	 * rejects is ignored (the previous one is kept, one WARN).
	 *
	 * Must be cheap (a counter read) and safe on any thread, the camera open
	 * or closed. Optional: NULL (or a plug-in whose struct_size predates it) =
	 * the calibration read at registration is used until the service restarts,
	 * as before. Appended per ADR-020 (append-only within a major; gated by
	 * @ref struct_size; no XRT_PLUGIN_API_VERSION_CURRENT bump) after
	 * @ref stereo_camera_release_still. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CALIB_GENERATION.
	 */
	uint32_t (*stereo_camera_get_calibration_generation)(struct xrt_plugin_instance *inst, uint32_t index);

	/*!
	 * @name Stereo camera v9 GPU frames (XR_DXR_stereo_camera spec v9 §5.10, §9c)
	 *
	 * Appended per ADR-020 (append-only within a major; gated by
	 * @ref struct_size; no XRT_PLUGIN_API_VERSION_CURRENT bump) after
	 * @ref stereo_camera_get_calibration_generation. The four come as a set:
	 * the runtime uses GPU delivery only when all four are present (@ref
	 * xrt_plugin_iface_has_stereo_camera_gpu_frames) and the camera's caps
	 * advertise XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS. Announced by
	 * @ref XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_GPU_FRAMES.
	 *
	 * **The runtime asks; the plug-in never switches by itself.** A camera
	 * opens in CPU delivery and delivers GPU frames only after
	 * stereo_camera_set_delivery(GPU). A plug-in setting may withhold the
	 * capability (report no GPU_PAIRS); it never forces GPU delivery on a
	 * runtime that did not ask.
	 * @{
	 */

	/*!
	 * What GPU delivery camera @p index offers. Pure and cheap, any thread,
	 * the camera open or closed. An error, or flags without
	 * XRT_PLUGIN_STEREO_CAMERA_GPU_PAIRS = none.
	 */
	xrt_result_t (*stereo_camera_get_gpu_caps)(struct xrt_plugin_instance *inst,
	                                           uint32_t index,
	                                           struct xrt_plugin_stereo_camera_gpu_caps *out);

	/*!
	 * Switch the OPEN camera's delivery to @p delivery (an @ref
	 * xrt_plugin_stereo_camera_delivery) on its camera thread, between two
	 * wait_frame calls, like @ref stereo_camera_set_mode: a RECONFIGURE
	 * (frames may pause <= 500 ms; sequence numbers keep counting). With
	 * XRT_PLUGIN_STEREO_CAMERA_DELIVERY_NEW_BUFFER_SET in @p flags (or on any
	 * change of delivery, and on set_mode) the plug-in stops issuing captures
	 * into every buffer it handed out so far BEFORE it returns, and delivers
	 * later frames in fresh buffers (buffer_set moves). Captures already in
	 * flight at that instant may still land. Taken frames of the old set stay
	 * valid until released. An error = the delivery did not change (the
	 * runtime falls back or ends its GPU streams).
	 */
	xrt_result_t (*stereo_camera_set_delivery)(struct xrt_plugin_stereo_camera *cam,
	                                           uint32_t delivery,
	                                           uint32_t flags);

	/*!
	 * Take the GPU frame the last wait_frame returned (called on the camera
	 * thread after a WAIT_OK with format XRT_PLUGIN_STEREO_CAMERA_FORMAT_GPU_PAIR,
	 * before stereo_camera_release_frame; at most once per frame). XRT_SUCCESS
	 * = @p out filled (struct_size preset, zero-filled) and the frame is the
	 * runtime's until @ref stereo_camera_release_gpu_frame(token):
	 * stereo_camera_release_frame then ends only the wait cycle, and the
	 * plug-in must not let the producer write either buffer meanwhile. A frame
	 * the runtime does not take goes back to the source at
	 * stereo_camera_release_frame. The runtime never holds more than the
	 * camera's max_frames_out taken frames; should it hold that many, the
	 * plug-in drops new captures (latest-wins, counted) and never blocks its
	 * capture callbacks or the producer.
	 */
	xrt_result_t (*stereo_camera_take_gpu_frame)(struct xrt_plugin_stereo_camera *cam,
	                                             struct xrt_plugin_stereo_camera_gpu_frame *out);

	/*!
	 * Give back taken frame @p token: its buffers may be written again. Any
	 * thread (it may run concurrently with wait_frame and the other camera
	 * calls), never blocks, any order, exactly once per taken frame, and always
	 * before @ref stereo_camera_close of that camera (the runtime gives back
	 * every frame it still holds first, whatever its clients do). The runtime
	 * passes no client fence down: it gives a frame back only once every client
	 * finished reading it, or when it closes the camera.
	 */
	void (*stereo_camera_release_gpu_frame)(struct xrt_plugin_stereo_camera *cam, uint64_t token);

	/*! @} */

	/*!
	 * The inter-eye capture gap of the frame the last wait_frame returned and
	 * the device rotation over that gap (@ref
	 * xrt_plugin_stereo_camera_frame_motion), identified the same way as @ref
	 * stereo_camera_get_capture_result: called on the camera's thread after a
	 * WAIT_OK, before stereo_camera_release_frame, at most once per frame, in
	 * CPU and GPU delivery alike. XRT_SUCCESS = @p out filled (struct_size
	 * preset, zero-filled; set the flags you mean); anything else, or flags 0 =
	 * nothing known for this frame (the runtime then rectifies it as before).
	 *
	 * Called from the frame path for every delivered frame: it must not block,
	 * wait on a sensor or take a lock the capture callbacks hold for long — the
	 * plug-in computes the values when it pairs the frame (or keeps the sensor
	 * history to compute them from) and this call only copies them out. A
	 * rotation the plug-in cannot cover with real samples spanning the whole
	 * gap is reported without ROTATION_VALID, never extrapolated. The runtime
	 * applies its own sanity limits on top and may ignore a frame's values.
	 *
	 * Optional: NULL (or a plug-in whose struct_size predates it) = no
	 * per-frame motion; frames are rectified exactly as before. Appended per
	 * ADR-020 (append-only within a major; gated by @ref struct_size; no
	 * XRT_PLUGIN_API_VERSION_CURRENT bump) after @ref
	 * stereo_camera_release_gpu_frame. Announced by @ref
	 * XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_FRAME_MOTION.
	 */
	xrt_result_t (*stereo_camera_get_frame_motion)(struct xrt_plugin_stereo_camera *cam,
	                                               struct xrt_plugin_stereo_camera_frame_motion *out);
};

/*!
 * Defined when @ref xrt_plugin_iface carries
 * xrt_plugin_iface::stereo_camera_enumerate_modes and
 * xrt_plugin_iface::stereo_camera_set_mode (XR_DXR_stereo_camera v8).
 */
#define XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_MODES 1

/*!
 * Defined when @ref xrt_plugin_iface carries
 * xrt_plugin_iface::stereo_camera_get_control_caps,
 * xrt_plugin_iface::stereo_camera_set_controls and
 * xrt_plugin_iface::stereo_camera_get_capture_result (XR_DXR_stereo_camera v8).
 */
#define XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CONTROLS 1

/*!
 * Defined when @ref xrt_plugin_iface carries
 * xrt_plugin_iface::stereo_camera_request_still,
 * xrt_plugin_iface::stereo_camera_poll_still and
 * xrt_plugin_iface::stereo_camera_release_still (XR_DXR_stereo_camera v8).
 */
#define XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_STILL 1

/*!
 * Defined when @ref xrt_plugin_iface carries
 * xrt_plugin_iface::stereo_camera_get_calibration_generation (a calibration
 * that changes while the service runs: re-read, rectifier rebuilt, frames'
 * calibrationGeneration moved), so a plug-in built against an older runtime
 * header can #ifdef-guard filling it.
 */
#define XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CALIB_GENERATION 1

/*!
 * Defined when @ref xrt_plugin_stereo_camera_calibration carries
 * xrt_plugin_stereo_camera_calibration::source (appended, gated by its
 * struct_size; XR_DXR_stereo_camera v8), so a plug-in built against an older
 * runtime header can #ifdef-guard filling it.
 */
#define XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_CALIB_SOURCE 1

/*!
 * Defined when @ref xrt_plugin_iface carries the v9 GPU-frame slots
 * (xrt_plugin_iface::stereo_camera_get_gpu_caps, ::stereo_camera_set_delivery,
 * ::stereo_camera_take_gpu_frame, ::stereo_camera_release_gpu_frame), @ref
 * xrt_plugin_stereo_camera_gpu_caps, @ref xrt_plugin_stereo_camera_gpu_frame
 * and XRT_PLUGIN_STEREO_CAMERA_FORMAT_GPU_PAIR (XR_DXR_stereo_camera v9 §9c),
 * so a plug-in built against an older runtime header can #ifdef-guard them.
 */
#define XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_GPU_FRAMES 1

/*!
 * Defined when @ref xrt_plugin_iface carries
 * xrt_plugin_iface::stereo_camera_get_frame_motion and this header defines
 * @ref xrt_plugin_stereo_camera_frame_motion and the
 * XRT_PLUGIN_STEREO_CAMERA_MOTION_* flags, so a plug-in built against an older
 * runtime header can #ifdef-guard filling it.
 */
#define XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA_FRAME_MOTION 1

//! True when @p iface's struct_size covers slot @p field and the slot is set.
#define XRT_PLUGIN_IFACE_SLOT_PRESENT(iface, field)                                                                    \
	((iface) != NULL &&                                                                                            \
	 (size_t)(iface)->struct_size >= offsetof(struct xrt_plugin_iface, field) + sizeof((iface)->field) &&          \
	 (iface)->field != NULL)

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::get_rendering_modes_for_monitor (ADR-047 Amendment 10),
 * so a plug-in built against an older runtime header can #ifdef-guard
 * filling it.
 */
#define XRT_PLUGIN_IFACE_HAS_RENDERING_MODES_FOR_MONITOR 1

/*!
 * True when @p iface implements @ref
 * xrt_plugin_iface::get_rendering_modes_for_monitor (and its struct_size
 * covers the slot).
 */
static inline bool
xrt_plugin_iface_has_rendering_modes_for_monitor(const struct xrt_plugin_iface *iface)
{
	return iface != NULL &&
	       iface->struct_size >= offsetof(struct xrt_plugin_iface, get_rendering_modes_for_monitor) +
	                                 sizeof(iface->get_rendering_modes_for_monitor) &&
	       iface->get_rendering_modes_for_monitor != NULL;
}

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::get_license_state (ADR-054 N5), so a plug-in built against
 * an older runtime header can #ifdef-guard filling it.
 */
#define XRT_PLUGIN_IFACE_HAS_GET_LICENSE_STATE 1

/*!
 * Defined when @ref xrt_plugin_iface carries @ref xrt_plugin_iface::activate
 * (ADR-054 N5), so a plug-in built against an older runtime header can
 * #ifdef-guard filling it.
 */
#define XRT_PLUGIN_IFACE_HAS_ACTIVATE 1

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::get_setting_status, so a plug-in built against an older
 * runtime header can #ifdef-guard filling it.
 */
#define XRT_PLUGIN_IFACE_HAS_SETTING_STATUS 1

/*!
 * The licence state of @p iface, with the absent-slot rule applied
 * (`not_applicable` unless the plug-in says otherwise). @p out is always a
 * valid, sanitised struct. Returns the state.
 */
static inline uint32_t
xrt_plugin_iface_license_state(const struct xrt_plugin_iface *iface, struct xrt_component_license_state *out)
{
	const bool has = iface != NULL &&
	                 iface->struct_size >=
	                     offsetof(struct xrt_plugin_iface, get_license_state) + sizeof(iface->get_license_state) &&
	                 iface->get_license_state != NULL;
	return xrt_component_license_query(has ? iface->get_license_state : NULL, out);
}

/*!
 * True when @p iface implements @ref xrt_plugin_iface::activate (and its
 * struct_size covers the slot).
 */
static inline bool
xrt_plugin_iface_has_activate(const struct xrt_plugin_iface *iface)
{
	return iface != NULL &&
	       iface->struct_size >= offsetof(struct xrt_plugin_iface, activate) + sizeof(iface->activate) &&
	       iface->activate != NULL;
}

/*!
 * The status of setting @p key of @p iface, with the absent-slot rule
 * applied (UNKNOWN unless the plug-in says otherwise; see
 * xrt_component_setting_status_query). @p out is always a valid, sanitised
 * struct. Returns the state.
 */
static inline uint32_t
xrt_plugin_iface_setting_status(const struct xrt_plugin_iface *iface,
                                const char *key,
                                struct xrt_component_setting_status *out)
{
	const bool has = iface != NULL &&
	                 iface->struct_size >= offsetof(struct xrt_plugin_iface, get_setting_status) +
	                                           sizeof(iface->get_setting_status) &&
	                 iface->get_setting_status != NULL;
	return xrt_component_setting_status_query(has ? iface->get_setting_status : NULL, key, out);
}

/*!
 * Values of @ref xrt_plugin_iface::get_viewer_policy. Stable (they cross the
 * plug-in ABI); 0 is deliberately not a value, so a zero-filled answer is
 * "unknown" and reads as FIXED.
 */
enum xrt_plugin_viewer_policy
{
	XRT_PLUGIN_VIEWER_POLICY_OWN = 1,         //!< the display owns the viewer (it tracks)
	XRT_PLUGIN_VIEWER_POLICY_EXTERNAL_OK = 2, //!< views may follow a viewer-tracking provider's viewer
	XRT_PLUGIN_VIEWER_POLICY_FIXED = 3,       //!< never viewer-coupled
};

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::get_viewer_policy (ADR-054 N6 Part 2), so a plug-in built
 * against an older runtime header can #ifdef-guard filling it.
 */
#define XRT_PLUGIN_IFACE_HAS_VIEWER_POLICY 1

/*!
 * True when @p iface implements @ref xrt_plugin_iface::get_viewer_policy (and
 * its struct_size covers the slot).
 */
static inline bool
xrt_plugin_iface_has_viewer_policy(const struct xrt_plugin_iface *iface)
{
	return iface != NULL &&
	       iface->struct_size >=
	           offsetof(struct xrt_plugin_iface, get_viewer_policy) + sizeof(iface->get_viewer_policy) &&
	       iface->get_viewer_policy != NULL;
}

/*!
 * The viewer policy of @p iface for @p display (NULL = its active panel), with
 * the absent-slot / unknown-value rule applied: FIXED unless the plug-in says
 * OWN or EXTERNAL_OK.
 */
static inline uint32_t
xrt_plugin_iface_viewer_policy(const struct xrt_plugin_iface *iface,
                               struct xrt_plugin_instance *inst,
                               const struct xrt_display_descriptor *display)
{
	if (!xrt_plugin_iface_has_viewer_policy(iface)) {
		return XRT_PLUGIN_VIEWER_POLICY_FIXED;
	}
	const uint32_t p = iface->get_viewer_policy(inst, display);
	return (p == XRT_PLUGIN_VIEWER_POLICY_OWN || p == XRT_PLUGIN_VIEWER_POLICY_EXTERNAL_OK)
	           ? p
	           : (uint32_t)XRT_PLUGIN_VIEWER_POLICY_FIXED;
}

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::get_claimed_cameras (ADR-043 Amendment 5), so a plug-in
 * built against an older runtime header can #ifdef-guard filling it.
 */
#define XRT_PLUGIN_IFACE_HAS_CLAIMED_CAMERAS 1

/*!
 * True when @p iface implements @ref xrt_plugin_iface::get_claimed_cameras
 * (and its struct_size covers the slot).
 */
static inline bool
xrt_plugin_iface_has_claimed_cameras(const struct xrt_plugin_iface *iface)
{
	return iface != NULL &&
	       iface->struct_size >=
	           offsetof(struct xrt_plugin_iface, get_claimed_cameras) + sizeof(iface->get_claimed_cameras) &&
	       iface->get_claimed_cameras != NULL;
}

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::describe_settings (N3c), so a plug-in built against an
 * older runtime header can #ifdef-guard filling it.
 */
#define XRT_PLUGIN_IFACE_HAS_DESCRIBE_SETTINGS 1

/*!
 * True when @p iface implements @ref xrt_plugin_iface::describe_settings (and
 * its struct_size covers the slot).
 */
static inline bool
xrt_plugin_iface_has_describe_settings(const struct xrt_plugin_iface *iface)
{
	return iface != NULL &&
	       iface->struct_size >=
	           offsetof(struct xrt_plugin_iface, describe_settings) + sizeof(iface->describe_settings) &&
	       iface->describe_settings != NULL;
}

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::create_dp_d3d11_lift (ADR-042), so a plug-in built against
 * an older runtime header can #ifdef-guard filling it.
 */
#define XRT_PLUGIN_IFACE_HAS_D3D11_LIFT_FACTORY 1

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::get_platform_state and this header defines
 * @ref xrt_plugin_platform_state / @ref xrt_plugin_platform_status (ADR-045),
 * so a plug-in built against an older runtime header can #ifdef-guard
 * implementing it.
 */
#define XRT_PLUGIN_HAS_PLATFORM_STATE 1

/*!
 * Defined when this header carries the platform-remedy additions (ADR-045
 * Amendment 2026-11-22): @ref XRT_PLUGIN_PLATFORM_FLAG_UPDATE_RECOMMENDED,
 * @ref XRT_PLUGIN_PLATFORM_FLAG_UPDATE_REQUIRED, the
 * @ref xrt_plugin_platform_status fields `installed_version`,
 * `required_version`, `action_label`, `action_url`, and
 * `XRT_PLUGIN_PLATFORM_STATUS_HAS`, so a plug-in built against an older
 * runtime header can #ifdef-guard filling them. No ABI bump.
 */
#define XRT_PLUGIN_HAS_PLATFORM_REMEDY 1

/*!
 * Defined when @ref xrt_plugin_iface carries the stereo camera slots
 * (ADR-043), so a plug-in built against an older runtime header can
 * #ifdef-guard filling them.
 */
#define XRT_PLUGIN_IFACE_HAS_STEREO_CAMERA 1

/*!
 * Defined when @ref xrt_plugin_stereo_camera_info carries @ref
 * xrt_plugin_stereo_camera_info::monitor_id (#1961), so a plug-in built
 * against an older runtime header can #ifdef-guard filling it.
 */
#define XRT_PLUGIN_STEREO_CAMERA_INFO_HAS_MONITOR_ID 1

/*!
 * Defined when @ref xrt_plugin_stereo_camera_info carries @ref
 * xrt_plugin_stereo_camera_info::frame_orientation (XR_DXR_stereo_camera v7)
 * and this header defines @ref xrt_plugin_stereo_camera_frame_orientation, so a
 * plug-in built against an older runtime header can #ifdef-guard filling it.
 */
#define XRT_PLUGIN_STEREO_CAMERA_INFO_HAS_FRAME_ORIENTATION 1

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::get_display_info_for_monitor and this header defines
 * @ref xrt_display_physical (multi-screen M1), so a plug-in built against an older runtime header can
 * #ifdef-guard implementing it.
 */
#define XRT_PLUGIN_IFACE_HAS_DISPLAY_INFO_FOR_MONITOR 1

/*!
 * True when @p iface implements @ref
 * xrt_plugin_iface::get_display_info_for_monitor (and its struct_size covers
 * the slot).
 */
static inline bool
xrt_plugin_iface_has_display_info_for_monitor(const struct xrt_plugin_iface *iface)
{
	return iface != NULL &&
	       iface->struct_size >= offsetof(struct xrt_plugin_iface, get_display_info_for_monitor) +
	                                 sizeof(iface->get_display_info_for_monitor) &&
	       iface->get_display_info_for_monitor != NULL;
}

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::create_dp_vk_for_screen and this header defines @ref
 * xrt_screen_binding (multi-screen M2), so a plug-in built against an older
 * runtime header can #ifdef-guard implementing it.
 */
#define XRT_PLUGIN_IFACE_HAS_CREATE_DP_FOR_SCREEN 1

/*!
 * True when @p iface implements @ref xrt_plugin_iface::create_dp_vk_for_screen
 * (and its struct_size covers the slot).
 */
static inline bool
xrt_plugin_iface_has_create_dp_vk_for_screen(const struct xrt_plugin_iface *iface)
{
	return iface != NULL &&
	       iface->struct_size >= offsetof(struct xrt_plugin_iface, create_dp_vk_for_screen) +
	                                 sizeof(iface->create_dp_vk_for_screen) &&
	       iface->create_dp_vk_for_screen != NULL;
}

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::create_dp_d3d11_for_screen (multi-screen M6, Windows), so
 * a plug-in built against an older runtime header can #ifdef-guard
 * implementing it.
 */
#define XRT_PLUGIN_IFACE_HAS_CREATE_DP_D3D11_FOR_SCREEN 1

/*!
 * True when @p iface implements @ref
 * xrt_plugin_iface::create_dp_d3d11_for_screen (and its struct_size covers the
 * slot).
 */
static inline bool
xrt_plugin_iface_has_create_dp_d3d11_for_screen(const struct xrt_plugin_iface *iface)
{
	return iface != NULL &&
	       iface->struct_size >= offsetof(struct xrt_plugin_iface, create_dp_d3d11_for_screen) +
	                                 sizeof(iface->create_dp_d3d11_for_screen) &&
	       iface->create_dp_d3d11_for_screen != NULL;
}

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::create_dp_metal_for_screen (multi-screen on macOS), so a
 * plug-in built against an older runtime header can #ifdef-guard
 * implementing it (pair it with XRT_DP_METAL_HAS_PRESENT_ORIGIN).
 */
#define XRT_PLUGIN_IFACE_HAS_CREATE_DP_METAL_FOR_SCREEN 1

/*!
 * True when @p iface implements @ref
 * xrt_plugin_iface::create_dp_metal_for_screen (and its struct_size covers the
 * slot).
 */
static inline bool
xrt_plugin_iface_has_create_dp_metal_for_screen(const struct xrt_plugin_iface *iface)
{
	return iface != NULL &&
	       iface->struct_size >= offsetof(struct xrt_plugin_iface, create_dp_metal_for_screen) +
	                                 sizeof(iface->create_dp_metal_for_screen) &&
	       iface->create_dp_metal_for_screen != NULL;
}

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::create_dp_d3d12_for_screen (multi-screen M6, Windows
 * D3D12), so a plug-in built against an older runtime header can
 * #ifdef-guard implementing it.
 */
#define XRT_PLUGIN_IFACE_HAS_CREATE_DP_D3D12_FOR_SCREEN 1

/*!
 * True when @p iface implements @ref
 * xrt_plugin_iface::create_dp_d3d12_for_screen (and its struct_size covers the
 * slot).
 */
static inline bool
xrt_plugin_iface_has_create_dp_d3d12_for_screen(const struct xrt_plugin_iface *iface)
{
	return iface != NULL &&
	       iface->struct_size >= offsetof(struct xrt_plugin_iface, create_dp_d3d12_for_screen) +
	                                 sizeof(iface->create_dp_d3d12_for_screen) &&
	       iface->create_dp_d3d12_for_screen != NULL;
}

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::get_screen_status and this header defines @ref
 * xrt_plugin_screen_status (ADR-051 D2), so a plug-in built against an older
 * runtime header can #ifdef-guard implementing it.
 */
#define XRT_PLUGIN_IFACE_HAS_GET_SCREEN_STATUS 1

/*!
 * True when @p iface implements @ref xrt_plugin_iface::get_screen_status (and
 * its struct_size covers the slot).
 */
static inline bool
xrt_plugin_iface_has_get_screen_status(const struct xrt_plugin_iface *iface)
{
	return iface != NULL &&
	       iface->struct_size >=
	           offsetof(struct xrt_plugin_iface, get_screen_status) + sizeof(iface->get_screen_status) &&
	       iface->get_screen_status != NULL;
}

/*!
 * Defined when @ref xrt_plugin_iface carries @ref
 * xrt_plugin_iface::create_dp_gl_for_screen (multi-screen M6, Windows OpenGL),
 * so a plug-in built against an older runtime header can #ifdef-guard
 * implementing it.
 */
#define XRT_PLUGIN_IFACE_HAS_CREATE_DP_GL_FOR_SCREEN 1

/*!
 * True when @p iface implements @ref xrt_plugin_iface::create_dp_gl_for_screen
 * (and its struct_size covers the slot).
 */
static inline bool
xrt_plugin_iface_has_create_dp_gl_for_screen(const struct xrt_plugin_iface *iface)
{
	return iface != NULL &&
	       iface->struct_size >= offsetof(struct xrt_plugin_iface, create_dp_gl_for_screen) +
	                                 sizeof(iface->create_dp_gl_for_screen) &&
	       iface->create_dp_gl_for_screen != NULL;
}

/*!
 * True when @p iface fills the whole stereo camera slot set (and its
 * struct_size covers it).
 */
static inline bool
xrt_plugin_iface_has_stereo_camera(const struct xrt_plugin_iface *iface)
{
	if (iface == NULL || iface->struct_size < offsetof(struct xrt_plugin_iface, stereo_camera_close) +
	                                              sizeof(iface->stereo_camera_close)) {
		return false;
	}
	return iface->stereo_camera_enumerate != NULL && iface->stereo_camera_get_calibration != NULL &&
	       iface->stereo_camera_open != NULL && iface->stereo_camera_wait_frame != NULL &&
	       iface->stereo_camera_release_frame != NULL && iface->stereo_camera_close != NULL;
}

/*!
 * True when @p iface fills the whole v9 GPU-frame slot set (and its
 * struct_size covers it). GPU delivery needs all four.
 */
static inline bool
xrt_plugin_iface_has_stereo_camera_gpu_frames(const struct xrt_plugin_iface *iface)
{
	return XRT_PLUGIN_IFACE_SLOT_PRESENT(iface, stereo_camera_get_gpu_caps) &&
	       XRT_PLUGIN_IFACE_SLOT_PRESENT(iface, stereo_camera_set_delivery) &&
	       XRT_PLUGIN_IFACE_SLOT_PRESENT(iface, stereo_camera_take_gpu_frame) &&
	       XRT_PLUGIN_IFACE_SLOT_PRESENT(iface, stereo_camera_release_gpu_frame);
}


/*
 *
 * Entry point.
 *
 */

/*!
 * Signature of the single C-ABI symbol each plug-in DLL must export as
 * @ref XRT_PLUGIN_ENTRYPOINT_NAME (`"xrtPluginNegotiate"`). Exported with
 * C linkage; no name mangling.
 *
 * @param      runtime_api_version       The @ref XRT_PLUGIN_API_VERSION_CURRENT
 *                                       (currently @ref XRT_PLUGIN_API_VERSION_2)
 *                                       the runtime speaks. Plug-ins compare
 *                                       this against the version they implement
 *                                       and may return
 *                                       `XRT_ERROR_PROBER_NOT_SUPPORTED` to
 *                                       bail cleanly if the runtime is too old
 *                                       or too new. The runtime also enforces
 *                                       the major match by rejecting any plug-in
 *                                       whose @p out_plugin_api_version differs
 *                                       (ADR-020 rule 3).
 * @param      host                      Pointer to the host's iface.
 *                                       `host->struct_size` tells the
 *                                       plug-in how much of the struct
 *                                       is defined for the host's
 *                                       version; plug-ins MUST NOT read
 *                                       past it.
 * @param[out] out_iface                 The plug-in's vtable. The
 *                                       plug-in MUST set
 *                                       `(*out_iface)->struct_size` to
 *                                       `sizeof(struct xrt_plugin_iface)`
 *                                       as known at its own compile time
 *                                       so the runtime can detect
 *                                       forward-version fields and clamp
 *                                       its reads.
 * @param[out] out_plugin_api_version    The @ref XRT_PLUGIN_API_VERSION_CURRENT
 *                                       (i.e. the major) the plug-in implements.
 *                                       Must equal the runtime's major or the
 *                                       loader rejects the plug-in.
 *
 * @return `XRT_SUCCESS` on negotiation success — the runtime proceeds to
 *         call `(*out_iface)->probe()`. `XRT_ERROR_PROBER_NOT_SUPPORTED`
 *         to decline cleanly (the runtime logs and skips). Any other
 *         `XRT_ERROR_*` is a hard failure: the runtime logs a warning
 *         and skips this plug-in.
 */
typedef xrt_result_t (*xrt_plugin_negotiate_fn_t)(uint32_t runtime_api_version,
                                                  const struct xrt_plugin_host_iface *host,
                                                  struct xrt_plugin_iface **out_iface,
                                                  uint32_t *out_plugin_api_version);


#ifdef __cplusplus
}
#endif
