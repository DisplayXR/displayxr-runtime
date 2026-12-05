// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Runtime-side loader for vendor plug-in DLLs.
 *
 * Implements the consumer side of the ABI defined in
 * `xrt/xrt_plugin.h`. On first call, the loader enumerates the
 * platform's discovery root — `HKLM\Software\DisplayXR\DisplayProcessors\*`
 * on Windows, JSON manifests under
 * `~/Library/Application Support/DisplayXR/DisplayProcessors/` on macOS,
 * `${XDG_DATA_HOME:-~/.local/share}/DisplayXR/DisplayProcessors/` plus
 * system roots on Linux, or sibling `libdxrp<NNN>_<id>.so` files in the
 * runtime APK's own lib dir on Android — sorts the registered plug-ins
 * by their `ProbeOrder` value (ascending; missing = 100), and tries
 * each in turn: load the DLL/dylib/`.so` → resolve `xrtPluginNegotiate`
 * → `iface->probe()`. The first plug-in whose probe returns
 * `XRT_SUCCESS` wins and is cached for the process's lifetime;
 * subsequent entries are not attempted. The discovery contract lives
 * at `docs/specs/runtime/plugin-discovery.md`.
 *
 * The loader is intentionally per-process and one-shot. Multi-vendor
 * heterogeneous setups (multiple active plug-ins concurrently) are a
 * v2 problem per the plan's non-goals (§3).
 *
 * The plug-in DLL handle is intentionally leaked for the process
 * lifetime — the iface holds the DP factories that get stored in
 * `xrt_system_compositor_info` and must remain callable until session
 * teardown.
 *
 * Issue #256 — vendor plug-in re-architecture.
 *
 * @ingroup target_common
 */

#pragma once

#include <stdbool.h>

#include "xrt/xrt_plugin.h"
#include "xrt/xrt_display_status.h" // struct xrt_status_platform_remedy

// The class-agnostic half (ADR-054 N2): the manifest-kind router, the
// Android file-name parse, the #328 core-DLL pin and the POSIX discovery
// roots live there now, under their `target_plugin_` names.
#include "target_component_loader.h"

#include <stddef.h>
#include <stdint.h>


#ifdef __cplusplus
extern "C" {
#endif

struct xrt_plugin_iface;

/*!
 * #1243/#1244: true when the plug-in's `struct vk_bundle` layout matches ours,
 * so its VK DP factory may be used. MUST gate every site that captures
 * `create_dp_vk` — a config-skewed table dispatches the wrong driver entries
 * and faults inside the GPU driver. Logs the reason when it returns false.
 */
bool
xrt_plugin_vk_abi_compatible(const struct xrt_plugin_iface *iface, const char *plugin_id);

/*!
 * Vendor-neutral descriptor for one registered plug-in, as discovered
 * from the platform's discovery root WITHOUT loading the DLL/dylib/`.so`.
 *
 * Used by diagnostic front-ends — `displayxr-cli dp list` and the Control
 * Panel — to enumerate the choices the loader would consider, plus their
 * `ProbeOrder`, without paying the cost (or the ADR-019 exposure) of
 * actually loading a vendor plug-in. All fields are UTF-8.
 */
struct target_plugin_desc
{
	char id[64];           /* discovery id (Windows subkey / manifest <id>) */
	char display_name[128];
	char vendor[64];
	char version[64];
	char binary_path[512];
	uint32_t probe_order; /* lower wins; missing defaults to 100 */
	/*! `Enabled` (Windows: HKCU over HKLM; POSIX: the manifest's `enabled`);
	 * true when absent (N3b, ADR-054 verb `enable|disable`). A disabled
	 * plug-in is listed but never tried by any scan. */
	bool enabled;
	/*!
	 * Where @ref enabled came from, for `displayxr-cli dp list` (the same
	 * vocabulary as the input provider's, input-provider-discovery.md §6):
	 *  - "user": a per-user HKCU `Enabled` is in force, whatever its value;
	 *  - "machine": disabled by HKLM `Enabled` = 0;
	 *  - "manifest": disabled by the POSIX manifest's `"enabled": false`;
	 *  - "default": enabled with no per-user value — which includes an
	 *    explicit HKLM `Enabled` = 1 / `"enabled": true`, because the shared
	 *    row reader records the value, not its presence.
	 */
	char enabled_source[12];
	/*! ADR-054 N4b: `enum target_component_provenance` of the binary, as
	 * @ref target_plugin_enumerate classified it (a lister checks explicitly;
	 * the verdict is cached per file for the process). */
	uint32_t provenance;
	char provenance_reason[160]; //!< one line: why that verdict
	char signer[128];            //!< leaf certificate CN when SIGNED; "" otherwise
};

/*!
 * Enumerate registered plug-ins from the platform's discovery root
 * WITHOUT loading them. Writes up to @p max descriptors to @p out and
 * returns the count (0 if the discovery root is absent / empty). The
 * order is the loader's own (ProbeOrder ascending, then id). Disabled
 * plug-ins are listed (with `enabled` false); malformed rows are not.
 *
 * This re-reads the discovery root every call (it is not cached like the
 * active-plug-in path); cheap enough for an interactive `dp list`. It also
 * runs the N4b provenance check on every listed binary (cached per file).
 */
int
target_plugin_enumerate(struct target_plugin_desc *out, int max);

/*!
 * Read the `PreferredPlugin` override — the plug-in id the loader tries
 * before the `ProbeOrder` sort. Writes the id (NUL-terminated) to @p out
 * and returns true iff a non-empty override is configured; otherwise
 * writes an empty string and returns false.
 *
 * Windows: `REG_SZ` `PreferredPlugin` at the discovery root
 * `Software\DisplayXR\DisplayProcessors` — HKCU first (per user, what
 * `displayxr-cli dp use <id>` writes without admin), then the HKLM 64-bit
 * view (`--machine`); N3b. POSIX: the `XRT_PREFERRED_PLUGIN_ID` env var,
 * else a `preferred` file in the per-user manifest dir.
 */
bool
target_plugin_get_preferred(char *out, size_t cap);

/*!
 * The GLOBAL display-driver preference a process starting now with this
 * environment would honour, and where it came from: the `DXR_PLUGIN_EXCLUSIVE`
 * pin (ENV; it outranks the preference in discovery), else the
 * `PreferredPlugin` store of @ref target_plugin_get_preferred — Windows HKCU
 * (USER) then HKLM (MACHINE); POSIX `XRT_PREFERRED_PLUGIN_ID` (ENV) then the
 * per-user `preferred` file (USER). Read-only, loads nothing, logs nothing.
 *
 * @return true with @p out / @p out_source (may be NULL) filled; false with ""
 *         and @ref XRT_STATUS_PREF_SOURCE_NONE when nothing is set.
 */
bool
target_plugin_get_global_preference(char *out, size_t cap, enum xrt_status_pref_source *out_source);

/*!
 * The licence state of the registered plug-in @p id (ADR-054 N5): negotiate
 * only (no probe, no instance), ask its `get_license_state` slot, unload.
 * @p out is always a valid struct (`not_applicable` when the plug-in reports
 * none). Returns false when @p id is not registered or its binary did not
 * load / negotiate. A lister's call: may load the registered binary, like
 * @ref target_plugin_describe_settings.
 */
bool
target_plugin_license_state(const char *id, struct xrt_component_license_state *out);

/*!
 * Whether the value in force of each of @p keys (@p count of them) takes
 * effect on this machine, as the registered plug-in @p id reports through
 * its `get_setting_status` slot: negotiate only (no probe, no instance), ask
 * once per key, unload — one load for the whole list. @p out[i] is always a
 * valid, sanitised struct (UNKNOWN when the plug-in reports nothing for that
 * key or has no slot). Returns false when @p id is not registered or its
 * binary did not load / negotiate. A lister's call, like
 * @ref target_plugin_license_state; the plug-in may spend a bounded probe.
 */
bool
target_plugin_setting_status(const char *id,
                             const char *const *keys,
                             int count,
                             struct xrt_component_setting_status *out);

/*!
 * Hand @p token to the registered plug-in @p id's `activate` slot (negotiate
 * only) and return what it said: the new state in @p out_state (may be NULL)
 * or its error line in @p err. The token is opaque and never logged.
 */
enum target_component_activate_result
target_plugin_activate(
    const char *id, const char *token, struct xrt_component_license_state *out_state, char *err, size_t err_cap);

/*!
 * The display-processor class's row in the shared component loader (ADR-054
 * N2): what the one options contract keys on (`target_component_get_setting`,
 * `displayxr-cli dp options|set|unset`, N3c). Static, never NULL.
 */
const struct target_component_class *
target_plugin_component_class(void);

struct target_component_setting_desc;

/*!
 * The settings plug-in @p id declares (N3c): its manifest `settings_schema`
 * (POSIX) merged with the binary's `describe_settings` slot, which means
 * loading + negotiating the registered binary (no probe) and unloading it
 * again — the same exposure as `dp list`'s status snapshot. Returns the
 * count written to @p out (up to @p max); 0 for an unregistered id or a
 * binary that declares nothing.
 */
int
target_plugin_describe_settings(const char *id, struct target_component_setting_desc *out, int max);

/*!
 * Set the MACHINE-WIDE `PreferredPlugin` override to @p id (a plug-in
 * discovery id). Takes effect for processes that begin discovery AFTER the
 * write — the loader is one-shot per process, so a running service must be
 * restarted (live re-select is #2051).
 *
 * Windows writes the HKLM 64-bit view and therefore requires administrator
 * rights (`displayxr-cli dp use --machine`; the per-user HKCU value, which
 * wins, is written by the CLI itself); returns @ref XRT_ERROR_NOT_AUTHORIZED
 * on access-denied, @ref XRT_ERROR_IPC_FAILURE on other write failures, and
 * @ref XRT_SUCCESS on success. POSIX has no machine store: this writes the
 * per-user `preferred` file.
 */
xrt_result_t
target_plugin_set_preferred(const char *id);

/*!
 * Clear the machine-wide `PreferredPlugin` override (restore normal
 * `ProbeOrder` discovery). Idempotent — clearing an unset override is
 * @ref XRT_SUCCESS. Same elevation / restart caveats as
 * @ref target_plugin_set_preferred.
 */
xrt_result_t
target_plugin_clear_preferred(void);

/*!
 * Returns the @ref xrt_plugin_iface for the active plug-in (whichever
 * registered plug-in's probe succeeded first per `ProbeOrder`), or
 * NULL if none claimed the system. NULL is the signal for callers to
 * fall back to the statically-linked driver symbols.
 *
 * Reasons the loader returns NULL:
 *   - Discovery root is absent or empty (no Windows registry key, no
 *     JSON manifests in any POSIX root — typical for developer builds
 *     that haven't run an installer or set `XRT_PLUGIN_SEARCH_PATH`).
 *   - Every registered plug-in failed to load, declined at
 *     `xrtPluginNegotiate`, or returned non-`XRT_SUCCESS` from
 *     `iface->probe()`.
 *
 * Thread-safety: not safe under concurrent first-call. The runtime
 * resolves this from `xrCreateInstance`, which is single-threaded
 * per the OpenXR spec.
 */
const struct xrt_plugin_iface *
target_plugin_get_active(void);

/*!
 * Outcome of the most recent discovery pass, for the `vendor_dp` self-test
 * check (#1212).
 *
 * `target_plugin_get_active()` returning non-NULL says only that SOMETHING
 * claimed the system — including the vendor-neutral sim_display fallback at
 * ProbeOrder 200. On hardware that has a vendor display that is the right
 * answer to the wrong question, and the self-test reported a green PASS over
 * a black screen.
 *
 * Discovery attempts candidates in ascending ProbeOrder and returns on the
 * first success, so a non-zero @ref rejected_count means a BETTER-RANKED
 * plug-in was present and failed to load — ABI reject, load failure, or a
 * declined probe. That is a misconfiguration, not a pass.
 */
struct target_plugin_discovery_summary
{
	//! Better-ranked candidates that FAILED TO LOAD (ABI reject, load error,
	//! probe error). These are misconfigurations and fail the self-test.
	int rejected_count;
	//! Better-ranked candidates that loaded cleanly and DECLINED their probe.
	//! Correct behaviour on hardware they do not serve — informational only,
	//! never a failure.
	int declined_count;
	//! Winning ProbeOrder, or UINT32_MAX when no plug-in is active.
	uint32_t active_probe_order;
	//! Best (lowest) ProbeOrder among the rejected, or UINT32_MAX if none.
	uint32_t best_rejected_order;
	//! Plug-in id of that best rejected candidate; empty when none.
	char best_rejected_id[64];
	//! Why it was rejected — ABI mismatch text where known.
	char best_rejected_reason[128];
	//! N3b (ADR-054 verb `enable|disable`): better-ranked plug-ins the
	//! first-call discovery SKIPPED because they are disabled (`Enabled` = 0 /
	//! `"enabled": false`), plus a disabled `PreferredPlugin`. Not a fault —
	//! the user asked for it — but `displayxr-cli selftest` says so, because
	//! "sim-display is active" on a box with a vendor panel otherwise reads as
	//! a mystery. Ids in the order they were skipped; at most 8 are kept.
	int skipped_disabled_count;
	char skipped_disabled_ids[8][64];
	//! REGISTRATION id (registry subkey / manifest id) of the winner; ""
	//! when none is active. Distinct from `iface->id`, the binary's own: one
	//! DLL registered under two ids (CI's `sim-display` + `sim-display-alt`)
	//! is two rows with one `iface->id`, and `Enabled` / `PreferredPlugin`
	//! name a ROW.
	char active_id[64];
};

/*!
 * Fill @p out with the discovery summary. Always safe to call; yields a
 * zeroed struct with `rejected_count == 0` when discovery never ran.
 */
void
target_plugin_get_discovery_summary(struct target_plugin_discovery_summary *out);

/*!
 * Outcome of the loader's most recent attempt at one registered plug-in
 * (ADR-045). Recorded per entry so diagnostics can say WHY a plug-in is not
 * the active one without re-loading anything.
 */
enum target_plugin_load_result
{
	TARGET_PLUGIN_RESULT_NOT_ATTEMPTED = 0,  //!< a better-ranked plug-in won first
	TARGET_PLUGIN_RESULT_ACTIVE,             //!< the active plug-in
	TARGET_PLUGIN_RESULT_CLAIMED,            //!< probe succeeded; loaded, not the active one
	TARGET_PLUGIN_RESULT_DECLINED,           //!< loaded, probe declined (not my hardware / platform)
	TARGET_PLUGIN_RESULT_BINARY_MISSING,     //!< registered Binary does not exist (orphan entry)
	TARGET_PLUGIN_RESULT_DEPENDENCY_MISSING, //!< binary exists, a library it imports does not
	TARGET_PLUGIN_RESULT_LOAD_FAILED,        //!< any other load failure
	TARGET_PLUGIN_RESULT_PATH_REFUSED,       //!< dev/build-tree path refused (#952)
	TARGET_PLUGIN_RESULT_NO_ENTRY_POINT,     //!< no xrtPluginNegotiate export
	TARGET_PLUGIN_RESULT_NEGOTIATE_FAILED,   //!< negotiate returned an error
	TARGET_PLUGIN_RESULT_ABI_MISMATCH,       //!< ADR-020 rule 3 reject
	TARGET_PLUGIN_RESULT_PROBE_FAILED,       //!< probe returned a hard error
	TARGET_PLUGIN_RESULT_UNTRUSTED,          //!< provenance UNVERIFIED with the gate enforcing (ADR-054 N4b)
	TARGET_PLUGIN_RESULT_DISABLED,           //!< `Enabled` = 0 / manifest `"enabled": false` — never tried (N3b)
};

/*!
 * Per-registered-plug-in record kept by the loader (ADR-045): the last load
 * outcome plus the platform state the plug-in reported through
 * `xrt_plugin_iface::get_platform_state` at that attempt. All strings UTF-8.
 */
struct target_plugin_status
{
	char id[64];
	char display_name[128]; //!< discovery-root DisplayName (never hardcoded)
	char version[64];       //!< discovery-root Version
	uint32_t probe_order;
	enum target_plugin_load_result result;
	//! OS error of a failed load (Win32 error code), 0 if none.
	uint32_t os_error;
	//! @ref xrt_plugin_platform_state; UNKNOWN when not reported.
	uint32_t platform_state;
	//! `XRT_PLUGIN_PLATFORM_FLAG_*`.
	uint32_t platform_flags;
	//! Vendor-written hint, shown verbatim.
	char hint[XRT_PLUGIN_PLATFORM_HINT_MAX];
	//! Platform remedy (update notice), sanitised; all-empty when none
	//! (ADR-045 Amendment 2026-11-22). Advisory: nothing acts on it.
	struct xrt_status_platform_remedy remedy;
	//! Loader-written detail for a failure (ABI text, dlerror, ...); "" if none.
	char reason[160];
	//! A FALLBACK plug-in (same rule as @ref target_plugin_iface_is_fallback).
	bool fallback;
	//! `XRT_STATUS_API_BIT_*` DP factories the iface offers, recorded before
	//! probe() — so known for a plug-in that then DECLINED too; 0 if never loaded.
	uint32_t dp_apis;
	//! ADR-054 N4b: `enum target_component_provenance` of the binary at the
	//! last attempt (UNKNOWN when the file could not even be found).
	uint32_t provenance;
	//! Leaf certificate CN when SIGNED; "" otherwise.
	char signer[128];
	//! One line: why that provenance verdict (incl. the allowlist row to write).
	char provenance_reason[224]; //!< mirrors target_component_entry (PR B widened it: the elevated-host reason + digest is > 160)
	//! ADR-054 N5: the plug-in's licence state at the last attempt (after
	//! probe() when it got that far); `not_applicable` when it reports none
	//! or was never negotiated.
	struct xrt_component_license_state license;
};

/*!
 * Copy the loader's per-plug-in records (one per registered plug-in it has
 * seen this process, in first-seen order) into @p out; returns the count.
 * The active plug-in's platform state is re-queried live (the slot is cheap
 * and thread-safe by contract), so a vendor plug-in that later reports
 * NO_DISPLAY shows it. Safe from any thread; never loads anything.
 */
int
target_plugin_get_status(struct target_plugin_status *out, int max);

/*!
 * The first registered plug-in (in first-seen / probe order) that offers a
 * Metal DP factory but no Vulkan one, from what the loader recorded before each
 * probe() — a plug-in that loaded and declined counts. Never loads anything.
 * Fallback plug-ins are skipped. Returns false (and "") when there is none.
 */
bool
target_plugin_find_metal_only(char *out_id, size_t cap);

//! Short stable name for a @ref target_plugin_load_result ("ACTIVE", ...).
const char *
target_plugin_load_result_str(enum target_plugin_load_result r);

//! Short stable name for an @ref xrt_plugin_platform_state ("READY", ...).
const char *
target_plugin_platform_state_str(uint32_t state);

/*!
 * Live platform state of the active plug-in (`get_platform_state`, struct_size
 * gated). Returns false (and fills UNKNOWN) when none is active or it does not
 * report one. Thread-safe.
 */
bool
target_plugin_query_active_platform_state(struct xrt_plugin_platform_status *out);

/*!
 * Ask @p iface for its platform state through the struct_size-gated optional
 * slot (the loader's own query, exposed for tests). Sets `struct_size` to this
 * runtime's size and zero-fills before the call; afterwards forces every
 * string NUL-terminated and maps an unknown state to UNKNOWN. Returns false
 * (and an all-zero UNKNOWN record) when the plug-in does not report.
 */
bool
target_plugin_query_iface_platform_state(const struct xrt_plugin_iface *iface, struct xrt_plugin_platform_status *out);

/*!
 * ADR-045 Amendment 2026-11-22: the platform remedy @p ps carries, sanitised
 * into @p out (always fully written; all-empty when there is no remedy):
 * only the two `XRT_PLUGIN_PLATFORM_FLAG_UPDATE_*` bits count, every string is
 * copied bounded and NUL-terminated, and an `action_url` that fails
 * @ref target_plugin_remedy_url_ok is dropped (logged at DEBUG). The
 * `installed_version` is kept whenever the plug-in fills it (a fact a report
 * needs, notice or not); the other strings only while a remedy bit is set.
 * Returns true when a remedy bit is set.
 */
bool
target_plugin_platform_remedy_from_status(const struct xrt_plugin_platform_status *ps,
                                          struct xrt_status_platform_remedy *out);

/*!
 * The URL rule for a remedy's `action_url`: an absolute `https://` URL with a
 * host, no spaces, quotes, backslashes, angle brackets or control characters.
 * The scheme compares case-insensitively.
 */
bool
target_plugin_remedy_url_ok(const char *url);

/*!
 * Is @p iface a FALLBACK plug-in (ADR-045 D3)? True when it reports
 * `XRT_PLUGIN_PLATFORM_FLAG_FALLBACK`; for a plug-in that does not report
 * platform state, true only for the runtime's own simulation plug-in id
 * (`sim-display`) — never decided by a vendor id.
 */
bool
target_plugin_iface_is_fallback(const struct xrt_plugin_iface *iface);

/*!
 * Returns the @ref xrt_plugin_instance handle returned by the active
 * plug-in's `iface->probe()`, or NULL if no plug-in is active or the
 * plug-in's probe yielded a NULL instance (the v1 sim_display and
 * leia plug-ins both do — they store driver state in file-scope
 * statics inside the plug-in DLL). Pair with
 * `target_plugin_get_active()` when calling iface vtable methods
 * that take the instance handle.
 */
struct xrt_plugin_instance *
target_plugin_get_active_instance(void);

/*!
 * Re-enumerate the platform's discovery root and, if a STRICTLY-BETTER
 * (lower ProbeOrder) plug-in than the currently active one is now
 * registered (or no plug-in was active before), swap it in and return
 * its iface. Otherwise returns the unchanged current iface.
 *
 * No live swap (ADR-045 D3): when the active plug-in is NOT a fallback
 * (@ref target_plugin_iface_is_fallback), this returns it unchanged without
 * re-probing anything — a vendor plug-in that loses its display reports
 * NO_DISPLAY and stays selected.
 *
 * Concretely: addresses issue #342 — the service starts mid-install
 * with only `sim-display` registered (ProbeOrder 200) and bakes its
 * factory pointers into `xrt_system_compositor_info`; the vendor
 * plug-in (e.g. `leia-sr` at ProbeOrder 50) registers a moment later.
 * Service-mode compositors invoke
 * `xrt_system_compositor_info::refresh_display_processors` at
 * per-client compositor create, which calls this and then re-derives
 * the factory pointers, so the first app launch picks up the better
 * plug-in without a service restart.
 *
 * Thread-safety: mutex-guarded internally. Idempotent — repeated calls
 * with no new registration are cheap (re-enumerate + skip every entry
 * whose ProbeOrder is not strictly better than the active one). The
 * previously-active plug-in's DLL is intentionally LEAKED on swap,
 * consistent with the load path: the runtime never destroys a vtable
 * the compositor might still hold pointers into.
 */
const struct xrt_plugin_iface *
target_plugin_refresh_active(void);

/* Forward declarations — full defs in xrt/xrt_compositor.h and
 * os/os_display_edid.h; the .c includes those, the header stays lean. */
struct xrt_dp_factory_registry;
struct os_display_edid_list;
struct os_display_edid_monitor;

/*!
 * Map an enumerated EDID monitor list (`os_display_edid_enumerate`) into the
 * vendor-neutral @ref xrt_display_descriptor array handed to
 * `probe_displays()`. Assigns each monitor a stable-for-this-boot
 * `monitor_id` (hashed from EDID manufacturer/product + screen position, plus
 * the DRM connector / RandR output name where the platform has one),
 * converts `refresh_hz`→`refresh_mhz`, and maps `is_primary`→`flags` bit 0.
 * Writes up to @p max descriptors and returns the count. Also keeps the full
 * monitor records (connector, mm, device mode) in a runtime-private side
 * table keyed by monitor id; the descriptor struct (plug-in ABI) is unchanged.
 *
 * A monitor whose EDID reads back empty on an output and rect the previous
 * call knew with a real EDID keeps that identity for up to
 * @ref TARGET_EDID_CARRY_WINDOW_NS (@ref target_plugin_edid_carry), and a
 * follow-up re-enumeration is requested so the real EDID is read again.
 *
 * Issue #69 / ADR-015.
 */
uint32_t
target_plugin_build_descriptors(const struct os_display_edid_list *list,
                                struct xrt_display_descriptor *out,
                                uint32_t max);

/*!
 * How long a monitor whose EDID reads back empty may keep the identity last
 * read on the same output and desktop rect (ADR-051 D6). Covers a cable
 * reseat, where the compositor still lists the output before the kernel's
 * EDID is readable again; past it the monitor is treated as what it reads
 * as (a new, EDID-less display).
 */
#define TARGET_EDID_CARRY_WINDOW_NS (30ull * 1000ull * 1000ull * 1000ull)

//! What @ref target_plugin_edid_carry decided for one fresh record.
enum target_edid_carry
{
	TARGET_EDID_CARRY_NONE = 0, //!< Not a candidate: real EDID, or another output / rect.
	TARGET_EDID_CARRY_KEPT,     //!< @p cur borrowed @p prev's identity.
	TARGET_EDID_CARRY_EXPIRED,  //!< Same output and rect, but the window is over.
};

/*!
 * The mid-reseat identity rule (pure; used by
 * @ref target_plugin_build_descriptors). When @p cur has an all-zero EDID
 * triple (manufacturer, product, serial) and @p prev -- the record last built
 * for a monitor -- had a non-zero one on the same output (RandR output name
 * or DRM connector, whichever both carry) and the same desktop rect, and
 * @p now_ns is within @ref TARGET_EDID_CARRY_WINDOW_NS of @p prev_read_ns
 * (when @p prev's EDID was last actually read), copy @p prev's EDID-side
 * fields into @p cur: the triple, and the connector / mm / device mode /
 * display name / join where @p cur has none. Its monitor id and screen key
 * then come out as before. Nothing is copied unless KEPT.
 */
enum target_edid_carry
target_plugin_edid_carry(const struct os_display_edid_monitor *prev,
                         uint64_t prev_read_ns,
                         struct os_display_edid_monitor *cur,
                         uint64_t now_ns);

/*!
 * Build the per-monitor DP factory registry (issue #69 / ADR-015). Loads
 * every registered plug-in (reusing the already-active one), asks each for
 * its `probe_displays()` claims — or, for a plug-in without `probe_displays`
 * whose binary `probe()` succeeded, synthesizes a single
 * @ref XRT_DISPLAY_CLAIM_EDID claim on the primary monitor (single-display
 * back-compat; off-Windows the ACTIVE plug-in's lands on its panel's monitor
 * once @ref target_plugin_note_active_panel has run) — then resolves per monitor (highest confidence wins; ties by
 * ascending ProbeOrder) into @p out_registry. A monitor no plug-in claims
 * gets no entry.
 *
 * Vendor-blind: the registry stores only `void *` factory pointers, the
 * winning `iface->id` string, and the claim serial — no vendor symbols enter
 * the runtime link line (ADR-019). The loaded plug-in source set is cached
 * for the process lifetime (rebuilt when @ref target_plugin_refresh_active
 * swaps in a better plug-in). Mutex-guarded like the refresh path.
 *
 * Windows and desktop Linux enumerate monitors (Linux: RandR joined to DRM
 * sysfs, multi-screen M0) and load every registered plug-in as a claim
 * source; macOS and Android yield no monitors, so a 0-length descriptor list
 * resolves to an empty registry (`entry_count == 0`), signalling callers to
 * use the scalar `dp_factory_*` fields.
 */
void
target_plugin_resolve_displays(const struct xrt_display_descriptor *descriptors,
                               uint32_t descriptor_count,
                               struct xrt_dp_factory_registry *out_registry);

/*!
 * The runtime-private record behind a monitor id from the last
 * @ref target_plugin_build_descriptors: the descriptor the plug-ins saw and
 * the full EDID/placement record (mm, connector, output name, device mode).
 * Either out-param may be NULL. False when the id is unknown (or the
 * platform enumerates no monitors). Multi-screen M1: feeds the per-screen
 * info that `xrEnumerateDisplaysDXR` reports.
 */
bool
target_plugin_get_monitor_record(uint64_t monitor_id,
                                 struct xrt_display_descriptor *out_desc,
                                 struct os_display_edid_monitor *out_mon);

/*!
 * The stable screen key of a monitor from the last
 * @ref target_plugin_build_descriptors (display dashboard phase 7):
 * `"<PNP>-<PROD>-<SERIAL>"`, `"@<device>"`-qualified when the serial is 0 or
 * two monitors would collide; `"<PNP>-<vendor serial>"` when a plug-in's
 * claim carries a vendor serial (#2250 —
 * `target_screen_keys_build_ex`; known after the first
 * @ref target_plugin_resolve_displays, then remembered across re-probes). The
 * identity a per-screen display-processor preference is stored under — unlike
 * the per-boot monitor id it survives a reboot. @p out_device (may be NULL)
 * receives the OS device name used to qualify it. False when the id is unknown.
 */
bool
target_plugin_get_monitor_key(uint64_t monitor_id, char *out_key, size_t key_cap, char *out_device, size_t device_cap);

/*!
 * The EDID-form ("legacy", pre-#2250) key of a monitor whose current key is
 * the vendor-serial form. True — and @p out_key filled — only when it differs
 * from @ref target_plugin_get_monitor_key's; else false and @p out_key = "".
 * A preference stored under it still applies (and is re-keyed, per user).
 */
bool
target_plugin_get_monitor_legacy_key(uint64_t monitor_id, char *out_key, size_t key_cap);

/*!
 * Let this process re-key a per-user per-screen preference stored under a
 * monitor's legacy key (#2250) — rewrite the user's settings file during
 * @ref target_plugin_resolve_displays. Off by default: only displayxr-service
 * and the CLI (`dp use/reset --screen`, `displays --claims`) turn it on; an
 * app's in-process runtime never rewrites the file, it only WARNs once.
 */
void
target_plugin_set_screen_key_rekey(bool allowed);

/*!
 * One plug-in that claimed a monitor (at any confidence) in the last
 * @ref target_plugin_resolve_displays: a plug-in that can drive it.
 */
struct target_plugin_screen_candidate
{
	char plugin_id[64];  //!< The claiming plug-in's id.
	uint32_t confidence; //!< `enum xrt_display_claim_confidence` value of its claim.
};

/*!
 * Every plug-in whose `probe_displays` claimed @p monitor_id in the last
 * @ref target_plugin_resolve_displays, in source order (ascending ProbeOrder),
 * winner or not (display dashboard: the per-screen selector's options).
 * Writes up to @p max entries and their count to @p out_count. False when the
 * id is unknown, no resolve has run, or the last resolve asked only the active
 * plug-in (the POSIX claim-source shortcut), so the list would be incomplete.
 */
bool
target_plugin_get_monitor_candidates(uint64_t monitor_id,
                                     struct target_plugin_screen_candidate *out,
                                     uint32_t max,
                                     uint32_t *out_count);

struct xrt_plugin_display_info;
struct os_display_edid_monitor;
struct os_display_panel_hint;

/*!
 * Which descriptor a plug-in WITHOUT `probe_displays` gets its synthesized
 * back-compat claim on. Pure — the policy behind the loader's synthesized
 * claim, exposed so it can be pinned by tests.
 *
 * The primary monitor (flags bit 0), else descriptor 0. Off-Windows, when
 * @p panel describes the plug-in's panel (non-zero pixel size), the monitor
 * that panel matches instead, by the ADR-033 rules: a non-(0,0) origin inside
 * a monitor whose own origin is known, then the connector's device mode, then
 * the pixel size, ties broken on physical size. The loader passes the ACTIVE
 * plug-in's noted panel (@ref target_plugin_note_active_panel) and nothing
 * for any other plug-in. Windows always gets the primary.
 *
 * @param monitors Per-descriptor enumeration records (mm, device mode,
 *                 origin_unknown), aligned with @p descs; NULL, or NULL
 *                 entries, for "not known".
 * @param panel    The plug-in's panel; NULL = not known.
 */
uint32_t
target_plugin_backcompat_claim_index(const struct xrt_display_descriptor *descs,
                                     uint32_t n,
                                     const struct os_display_edid_monitor *const *monitors,
                                     const struct os_display_panel_hint *panel);

/*!
 * Record what the ACTIVE plug-in reported about its panel
 * (`get_display_info`: pixel size, physical size, desktop origin). Called
 * wherever the runtime pulls that info (the builder at system create, and the
 * display-info apply path on refresh). Off-Windows it steers the active
 * plug-in's back-compat display claim — the one synthesized when it has no
 * `probe_displays` — onto the monitor that matches the panel by the ADR-033
 * rules, instead of the primary monitor. No effect on Windows, and none on a
 * plug-in that implements `probe_displays`.
 */
void
target_plugin_note_active_panel(const struct xrt_plugin_display_info *pdi);

/*!
 * Release the plug-in instances that were loaded ONLY as display-claim sources
 * (not the active plug-in), and drop the cached source set so the next
 * resolve re-collects. Called at xrt_instance teardown, after the system (and
 * with it the registry that referenced those sources) is gone.
 *
 * macOS/Linux only. Windows has always kept its claim sources for the process
 * lifetime and is unchanged here; Android has no claim-only sources.
 */
void
target_plugin_release_claim_sources(void);

/*!
 * Display hotplug (ADR-047 Amendment 8): make the next
 * @ref target_plugin_resolve_displays consult every loadable plug-in, loading
 * the ones that are not display-claim sources yet — typically a vendor
 * plug-in whose `probe()` declined at instance create because its panel was
 * not attached. Existing sources are never re-probed or released (a live
 * segment DP may come from them). A no-op when PreferredPlugin pins the active
 * plug-in and it alone decided the last resolve (#1874), and before the first
 * resolve (which collects from scratch).
 *
 * macOS, Linux and Windows (#2305). Android: returns 0 (one plug-in).
 *
 * @return the number of plug-ins newly added as claim sources.
 */
uint32_t
target_plugin_rescan_claim_sources(void);

#ifdef __cplusplus
}
#endif
