// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Conversion-provider diagnostics without a service (ADR-053 §7):
 *         enumerate -> negotiate -> probe -> describe -> select, NO model load.
 *
 * The one headless pass behind `displayxr-cli selftest` (check
 * `conversion_providers`, exit 13), `displayxr-cli conv list|status` when no
 * service is reachable (`source: headless`) and the headless status snapshot's
 * `conv_providers[]` / `conv_tasks[]` rows. It calls only the provider's [C]
 * slots plus `probe` (spec §2.3: <= 100 ms, no model load, no network) and
 * `destroy`; never `warm`, never a stream or a job. "The CLI never loads a
 * second model instance" (spec §7.1).
 *
 * The rows it produces are the snapshot's own row types
 * (`struct xrt_status_conv_provider` / `struct xrt_status_conv_task`), so the
 * headless and the service paths print through the same serialisers.
 *
 * The legacy `dp-lift` adapter row (spec §4.5) is described STATICALLY here:
 * declared when the active display plug-in exposes the lift-only factory,
 * without calling it. The service's adapter (#2003) replaces this with its
 * live row, registered on the same test (#2769): no lift-only factory = the
 * display driver offers no lift = no dp-lift row, headless or live.
 *
 * @ingroup target_common
 */

#pragma once

#include "xrt/xrt_display_status.h"
#include "xrt/xrt_conversion_plugin.h"

#include "target_component_loader.h" // enum target_component_activate_result

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct xrt_plugin_iface;
struct xrt_conversion_plugin_entry;

//! Task slots a policy carries (XRT_CONV_TASK_NONE .. RESERVED_FIRST - 1).
#define TARGET_CONV_POLICY_TASKS 10
//! Per-user `Enabled` overrides a policy carries.
#define TARGET_CONV_POLICY_MAX_OVERRIDES 16

//! Registry root (HKLM and HKCU) of everything conversion (spec §3.1).
#define TARGET_CONV_REG_ROOT "Software\\DisplayXR\\ConversionProviders"

/*!
 * The effective §3.1 policy, already resolved (HKCU over HKLM unless
 * `Policy\Lock`). Windows reads the registry. Desktop POSIX reads one root
 * value, `AllowResearchOnly`, from the per-user file
 * @ref TARGET_CONV_RESEARCH_FILE (spec §3.5); the rest stays at its default
 * there (the manifests carry `enabled`).
 */
struct target_conv_policy
{
	bool policy_lock;         //!< HKLM `Policy\Lock` = 1
	bool allow_research_only; //!< resolved `AllowResearchOnly`
	//! Resolved `AllowDownloads` (default true; `DXR_CONV_ALLOW_DOWNLOADS=0` in
	//! this process forces it off): may the model store fetch a missing model.
	bool allow_downloads;
	//! Resolved `PreferredProvider\<task>` per XRT_CONV_TASK_* ("" = none).
	char preferred[TARGET_CONV_POLICY_TASKS][96];
	//! Per-user `ConversionProviders\<id>\Enabled` overrides (HKCU; ignored under Policy\Lock).
	uint32_t override_count;
	struct
	{
		char id[64];
		bool enabled;
	} overrides[TARGET_CONV_POLICY_MAX_OVERRIDES];
};

/*!
 * Result of one headless pass. Plain data; nothing in it points into a
 * provider binary (every binary is unloaded again before the pass returns).
 */
struct target_conv_status
{
	uint32_t provider_count;
	struct xrt_status_conv_provider providers[XRT_STATUS_MAX_CONV_PROVIDERS];
	uint32_t task_count;
	struct xrt_status_conv_task tasks[XRT_STATUS_MAX_CONV_TASKS];

	uint32_t registered;     //!< registry rows / manifests enumerated (incl. malformed / disabled)
	uint32_t negotiated;     //!< providers that negotiated at ABI 1
	uint32_t malformed_rows; //!< registry rows / manifests unusable (reported, never a selftest failure)

	//! Capabilities rejected by descriptor validation (spec §7.2), across
	//! providers, plus out-of-range get_state answers. Non-zero = selftest exit 13.
	uint32_t bad_descriptors;
	char bad_note[192]; //!< "<id>: <first error>" of the first offender ("" = none)

	//! The static dp-lift row was declared (active plug-in has the lift-only factory).
	bool dp_lift_declared;
	char dp_lift_note[160];

	//! #2029: the Â§3.2 kill switch that emptied this pass ("DXR_CONV" /
	//! "DXR_LIFT"; "" = none). Set only by target_conv_status_build_headless.
	char kill_switch[16];

	struct target_conv_policy policy; //!< what selection ran with

	//! target_conv_status_build_from_entries_hinted: the hint chose the task's
	//! `selected` row (false = no hint, or it fell through to normal selection).
	bool hint_applied;
};

/*!
 * Discovery spec Â§3.2 (#2029): `DXR_CONV=0` -- no conversion service at all --
 * or its alias `DXR_LIFT=0`, in THIS process's environment (the service reads
 * its own; a variable set on a client never reaches it). Returns the name of
 * the variable that engaged it ("DXR_CONV" wins when both are set), or NULL.
 */
const char *
target_conv_kill_switch(void);

/*!
 * #2029: apply @p policy's per-user `Enabled` override (HKCU, ignored under
 * `Policy\Lock`) to an enumerated @p e. Override 0: not enabled, and a
 * NOT_LOADED entry becomes DISABLED (never loaded); override 1: enabled, and a
 * DISABLED (HKLM `Enabled` = 0) entry becomes NOT_LOADED again. Returns the
 * effective `enabled`. @p policy may be NULL (no override).
 */
bool
target_conv_policy_apply_override(const struct target_conv_policy *policy, struct xrt_conversion_plugin_entry *e);

/*! The effective `Enabled` of a provider with no registry row (the built-in
 *  dp-lift adapter): the per-user override, else @p dflt. */
bool
target_conv_policy_enabled(const struct target_conv_policy *policy, const char *id, bool dflt);

/*!
 * Read the effective policy (Windows registry; desktop POSIX: the per-user
 * `AllowResearchOnly` file, the rest default). Never fails; an unreadable
 * value is "absent".
 */
void
target_conv_policy_read(struct target_conv_policy *out);

/*!
 * Only what the model store gates on: `Policy\Lock`, `AllowDownloads` and
 * `AllowResearchOnly` (the rest of @p out is zero). A few value reads, for the
 * satellite host's store, which re-reads them when a decision depends on them.
 */
void
target_conv_policy_read_store(struct target_conv_policy *out);

/*!
 * POSIX `AllowResearchOnly` (spec §3.5): a file of this name in the per-user
 * manifest dir (target_component_user_dir), the `force_qwerty` /
 * `emulated_controllers` convention — but opt-IN: on only when its first
 * byte is '1'; absent, empty or anything else is off. What
 * `displayxr-cli conv research on|off` writes. No machine tier: a package
 * never writes a user's home, so a signed installer cannot turn it on.
 */
#define TARGET_CONV_RESEARCH_FILE "conversion-allow-research-only"

//! The POSIX file's verdict from its contents (@p len bytes; pure, for tests).
bool
target_conv_research_file_parse(const char *bytes, size_t len);

/*!
 * Absolute path of @ref TARGET_CONV_RESEARCH_FILE; false where there is no
 * per-user dir (Windows, Android, no HOME). @p create_dir makes the dir.
 */
bool
target_conv_research_file_path(char *out, size_t cap, bool create_dir);

/*!
 * The per-user `Enabled` override @p policy carries for @p id: 1 (HKCU
 * Enabled = 1), 0 (HKCU Enabled = 0), or -1 (none, or `Policy\Lock` makes
 * the machine value win). What the headless pass and the service's live
 * rows (#2051) both apply over the loader's HKLM `enabled`.
 */
int
target_conv_policy_enabled_override(const struct target_conv_policy *policy, const char *id);

/*!
 * Point this process's model store (conv_store_host_*) at the packs of
 * @p entries (`Packs` / `packs[]`, relative to each binary) under @p policy.
 * Packs are only ever added; the policy is replaced. Used by the service
 * (every registered provider) and the satellite host (its own provider).
 */
void
target_conv_store_configure(const struct xrt_conversion_plugin_entry *entries,
                            int count,
                            const struct target_conv_policy *policy);

/*!
 * The headless host (target_conv_status_headless_host) plus what the
 * satellite host answers for its one provider (spec §2.7, §5.4): `get_path`
 * (scratch + model-store root; no log directory) and `model_resolve` /
 * `model_request` against this process's model store, configured with
 * @p e's packs under @p policy. For a headless run that hosts @p e for real
 * (`conv run`); the store stays read-only to the provider — this process
 * verifies / downloads as the store's writer, like the satellite. Pair with
 * @ref target_conv_store_headless_release. Single provider, single thread.
 */
const struct xrt_conversion_plugin_host_iface *
target_conv_store_headless_host(const struct xrt_conversion_plugin_entry *e, const struct target_conv_policy *policy);

//! Shut the process model store down again (after the provider was destroyed).
void
target_conv_store_headless_release(void);

/*!
 * ADR-053 P4: fill @p snap's model-store root + pack rows from disk: the
 * registered providers' packs (`Packs` / `packs[]`) in the resolved root. No
 * IPC, no network, no hashing; never fails (an unreadable pack is skipped).
 */
void
target_conv_store_fill_snapshot(struct xrt_status_snapshot *snap);

//! Complete model variants target_conv_store_installed_read() keeps per provider.
#define TARGET_CONV_STORE_MAX_INSTALLED 96

//! Which model variants of one provider's packs are in the store (opaque keys).
struct target_conv_store_installed
{
	uint32_t count;
	uint64_t keys[TARGET_CONV_STORE_MAX_INSTALLED];
};

/*!
 * Read @p provider_id's complete variants (every file stamped, at its size)
 * from the process store's packs. Sizes and stamps only, no hashing.
 */
void
target_conv_store_installed_read(const char *provider_id, struct target_conv_store_installed *out);

//! Is there a variant in @p now that @p before does not have? (A removal alone is not a gain.)
bool
target_conv_store_installed_gained(const struct target_conv_store_installed *before,
                                   const struct target_conv_store_installed *now);

/*!
 * As target_conv_store_fill_snapshot() with an explicit @p root (its source
 * label @p source) and manifest paths (tests, and `conv models list`).
 */
void
target_conv_store_fill_snapshot_with(struct xrt_status_snapshot *snap,
                                     const char *root,
                                     const char *source,
                                     const char *const *pack_paths,
                                     uint32_t pack_count);

/*!
 * The registered providers' pack manifest paths (resolved against each
 * binary). Returns how many were written into @p out (each
 * XRT_CONV_LOADER_PATH_MAX wide), at most @p max.
 */
uint32_t
target_conv_store_registered_packs(char (*out)[512], uint32_t max);

/*!
 * The headless pass over the registered providers
 * (@ref target_conversion_plugin_enumerate) plus the static dp-lift row of
 * @p active_dp (may be NULL: no dp-lift row). Reads the policy itself. With
 * the kill switch engaged (@ref target_conv_kill_switch) it enumerates and
 * loads nothing: zero rows, @ref target_conv_status::kill_switch set.
 * Every negotiated binary is probed, described, destroyed and unloaded again.
 */
void
target_conv_status_build_headless(const struct xrt_plugin_iface *active_dp, struct target_conv_status *out);

/*!
 * The same pass over caller-supplied entries (tests hand stub DLLs in here;
 * the registry is never touched). @p entries are negotiated in place and
 * unloaded again before return. @p policy may be NULL (empty policy).
 */
void
target_conv_status_build_from_entries(struct xrt_conversion_plugin_entry *entries,
                                      int count,
                                      const struct xrt_plugin_iface *active_dp,
                                      const struct target_conv_policy *policy,
                                      struct target_conv_status *out);

/*!
 * As target_conv_status_build_from_entries, with a per-create preference
 * @p hint (lift spec 5, "<provider-id>[/<cap_id or model_id>]") applied to
 * @p hint_task's selection exactly as a hinted create applies it
 * (conv_select rule 3a): the task's `selected` row is what such a create
 * would bind. `conv run --provider` goes through this, so the CLI's provider
 * choice and an app's XrLiftProviderPreferenceDXR are one rule.
 */
void
target_conv_status_build_from_entries_hinted(struct xrt_conversion_plugin_entry *entries,
                                             int count,
                                             const struct xrt_plugin_iface *active_dp,
                                             const struct target_conv_policy *policy,
                                             uint32_t hint_task,
                                             const char *hint,
                                             struct target_conv_status *out);

/*!
 * `conv run --provider`'s STRICT rule (#2178): the provider @p st's
 * selection bound for @p task on @p lane (XRT_CONV_LANE_*; 0 = any). With
 * @p want set ("<id>[/<cap or model>]", the hint the pass ran with) it must be
 * that provider, bound BY the hint: a human named it, so an unknown, filtered
 * or terminal one is a refusal with the reason in @p why, never the app
 * fall-through. Returns the bound provider id (points into @p st), or NULL.
 */
const char *
target_conv_status_bound_provider(
    const struct target_conv_status *st, uint32_t task, uint32_t lane, const char *want, char *why, size_t why_size);

/*!
 * The host iface the headless pass negotiates providers with: the loader's
 * default host, plus a get_setting that answers `DXR_CONV_<ID>_<KEY>` from the
 * environment, then the provider's registry `Settings` / manifest "settings".
 * It answers only while @ref target_conv_status_build_from_entries is running
 * that provider (single-threaded; the callbacks carry no provider context).
 * Exposed so a caller can pre-negotiate an entry (status NEGOTIATED, iface set);
 * the pass then probes + describes it without loading anything.
 */
const struct xrt_conversion_plugin_host_iface *
target_conv_status_headless_host(void);

/*!
 * Bind the headless host to @p e (its get_setting / get_consent answer for
 * that provider only; NULL unbinds). The pass binds each entry itself; `conv
 * run` binds the one provider it hosts for the job (ADR-057).
 */
void
target_conv_status_set_headless_entry(const struct xrt_conversion_plugin_entry *e);

/*!
 * The licence state of the registered conversion provider @p id (ADR-054
 * N5): negotiate only (the headless host, so the provider reads its settings;
 * no probe, no describe), ask its `get_license_state` slot, unload. @p out is
 * always a valid struct (`not_applicable` when the provider reports none).
 * False when @p id is not registered or its binary did not load / negotiate.
 * A lister's call, single-threaded like the headless pass.
 */
bool
target_conv_license_state(const char *id, struct xrt_component_license_state *out);

/*!
 * Hand @p token to the registered provider @p id's `activate` slot (negotiate
 * only, headless host): the new state in @p out_state (may be NULL) or its
 * error line in @p err. The token is opaque and never logged. This reaches
 * the provider in THIS process; a provider that keeps its activation does so
 * itself, and one running in the service or its satellite host learns of it
 * the way it learns of any licence change.
 */
enum target_component_activate_result
target_conv_activate(
    const char *id, const char *token, struct xrt_component_license_state *out_state, char *err, size_t err_cap);

struct conv_registry;

/*!
 * ADR-053 (#2005): the service's LIVE rows. Same row builders as the headless
 * pass, over a copy of the running conversion core's registry
 * (`conv_core_copy_registry`): its readiness is the core's, not a fresh
 * get_state. Provider identity (display name, vendor, version, loader status,
 * ABI) comes from @p entries matched by id (may be NULL / 0; a provider with
 * no entry reads BUILT_IN). Never calls a provider.
 */
void
target_conv_status_from_registry(const struct conv_registry *reg,
                                 const struct xrt_conversion_plugin_entry *entries,
                                 int count,
                                 const struct target_conv_policy *policy,
                                 struct target_conv_status *out);

/*!
 * What is bound to one task row (the service: `conv_core_row_activity`).
 * @p provider_id is the row's provider; @p composed selects the composed row.
 */
typedef void (*target_conv_activity_fn)(
    void *ud, const char *provider_id, uint32_t cap_id, bool composed, uint32_t *out_streams, uint32_t *out_jobs);

/*!
 * #2029: fill every task row's `streams` / `jobs_queued` (service only; the
 * headless pass has neither and leaves them 0) by asking @p fn per row.
 */
void
target_conv_status_fill_activity(struct target_conv_status *st, target_conv_activity_fn fn, void *ud);

/*!
 * Copy the rows into @p snap (`conv_providers[]`, `conv_tasks[]`). Does not
 * derive warnings: call `u_status_warnings_derive` after.
 */
void
target_conv_status_to_snapshot(const struct target_conv_status *st, struct xrt_status_snapshot *snap);

/*!
 * A registry subkey name under the root that is policy, not a provider
 * (`Policy`, `PreferredProvider`, `Prewarm`). The loader does not know these
 * yet, so the headless pass drops such rows instead of listing them as
 * malformed providers.
 */
bool
target_conv_is_policy_subkey(const char *name);

#ifdef __cplusplus
}
#endif
