// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get core: the catalog model, the plan and the trust decisions,
 *         with no operating-system calls (ADR-064 steps 2 and 3).
 *
 * Everything the machine contributes (registry values, files, services,
 * monitor EDIDs, install receipts, the download cache) comes in through
 * @ref dxr_env, so this file builds and is unit-tested on every platform
 * (tests/tests_get_catalog.cpp) while dxr-get itself stays Windows-only.
 *
 * One model for both catalog schemas: a schema-1 document is converted to
 * the schema-2 shape when it is parsed, so the plan never branches on the
 * schema and no component name appears outside that one conversion.
 *
 * Spec: docs/specs/runtime/dxr-get.md, docs/specs/runtime/component-catalog.md.
 */

#pragma once

#include "get.h"
#include "get_update.h"
#include "get_vendor_setup.h"

#include <stdio.h>
#include <time.h>

#include "cjson/cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DXR_PLATFORM_WINDOWS "windows-x64"
#define DXR_PLATFORM_LINUX "linux-x86_64"

/*!
 * The one platform this engine installs for; other platforms' assets are
 * ignored. dxr-get's build sets DXR_GET_PLATFORM (get/CMakeLists.txt); a
 * build that does not (the unit tests) is a Windows engine until
 * @ref dxr_set_platform says otherwise.
 */
#ifndef DXR_GET_PLATFORM
#define DXR_GET_PLATFORM DXR_PLATFORM_WINDOWS
#endif
#define DXR_PLATFORM DXR_GET_PLATFORM

//! The platform key this engine reads assets and signers under (DXR_PLATFORM unless changed).
const char *
dxr_platform(void);

//! For the unit tests: judge the catalog as the engine of another platform would. NULL restores the default.
void
dxr_set_platform(const char *platform);

//! true when this engine installs Windows assets (Authenticode, the registry, `exe` installers).
bool
dxr_platform_is_windows(void);

/*!
 * TEST-ROOT-KEY builds of the POSIX engine only (get_main.c): accept
 * `file:///<absolute path>` asset URLs besides `https://`, so a fixture can
 * point at a local package and its `.sig`. Off in every build that ships.
 */
void
dxr_core_allow_file_urls(bool allow);

#define DXR_MAX_STEPS 32
#define DXR_MAX_PREREQS 32
//! Most `--accept-license` arguments one run takes.
#define DXR_MAX_ACCEPT 8

/*
 * Small helpers.
 */

//! Dotted numeric compare, up to 4 parts; anything after '-' or '+' is ignored.
int
dxr_vercmp(const char *a, const char *b);

//! ">=2.62.0" -> "2.62.0". NULL when @p req is NULL or empty.
const char *
dxr_floor_of(const char *req);

//! "YYYY-MM-DDTHH:MM:SSZ" -> unix seconds, 0 when malformed.
time_t
dxr_parse_utc(const char *s);

/*
 * Install receipt (HKLM\Software\DisplayXR\Catalog\<id> on Windows,
 * /var/lib/displayxr/catalog/<id>.json on Linux).
 */
struct dxr_receipt
{
	char id[96];
	char name[128];
	char item_class[40];
	char publisher[64];
	char version[64];
	char source_url[1024];
	char sha256[65];
	char file[260];
	char install_time[32];  //!< UTC, "YYYY-MM-DDTHH:MM:SSZ"
	char uninstall[1024];   //!< complete command line, "" when the catalog gave none
	char version_path[512]; //!< registry value that holds the installed version, "" when unknown
	char requires_ids[512]; //!< comma-separated catalog ids this item required
};

/*!
 * A receipt as the JSON document the POSIX engine stores: one object whose
 * keys are the Windows receipt's value names (`Name`, `Class`, `Publisher`,
 * `Version`, `SourceUrl`, `Sha256`, `File`, `InstallTime`, `UninstallCommand`,
 * `VersionPath`, `Requires`). The id is the file's name, not a key. Caller
 * frees with cJSON_free().
 */
char *
dxr_receipt_to_json(const struct dxr_receipt *r);

//! Parse what @ref dxr_receipt_to_json wrote. false unless it is an object with a non-empty `Version`.
bool
dxr_receipt_from_json(const char *text, size_t len, const char *id, struct dxr_receipt *r);

/*!
 * The POSIX `uninstall` rule `{ "kind": "package", "name" }`: the command the
 * receipt records, `apt-get remove -y <name>`. false when the asset has no
 * such rule or the name is not a Debian package name.
 */
bool
dxr_package_uninstall_command(const cJSON *asset, char *out, size_t out_size);

/*!
 * The package a recorded uninstall command removes. Only the exact form
 * @ref dxr_package_uninstall_command writes is accepted, so the engine runs a
 * fixed argv and never a command line taken from a file.
 */
bool
dxr_package_of_uninstall_command(const char *command, char *package, size_t package_size);

/*
 * What the machine contributes. Any callback may be NULL: it then answers
 * "absent" / "no".
 */
struct dxr_catalog;
struct dxr_probe_result;

struct dxr_env
{
	void *user;
	//! REG_SZ named as `HKLM\Sub\Key\Value` (64-bit view).
	bool (*reg_sz)(void *user, const char *full_path, char *out, size_t out_size);
	/*!
	 * The version of an installed package, as the platform's package manager
	 * records it (Linux: dpkg, `Status: install ok installed`). false when the
	 * package is not installed. The `dpkg` kind of an asset's `installed` rule.
	 */
	bool (*pkg_version)(void *user, const char *package, char *out, size_t out_size);
	//! DWORD (or decimal REG_SZ) under an `HKLM\...` key.
	bool (*reg_dword)(void *user, const char *key, const char *value, uint32_t *out);
	bool (*reg_key_exists)(void *user, const char *key);
	bool (*file_exists)(void *user, const char *path);
	bool (*service_exists)(void *user, const char *name);
	//! Windows says there is no such service. false when it could not be asked. Optional.
	bool (*service_absent)(void *user, const char *name);
	int (*edids)(void *user, struct dxr_edid_id *out, int max);
	//! Present USB devices' VID:PIDs (the `usb` detect rule, #2737).
	int (*usb)(void *user, struct dxr_usb_id *out, int max);
	bool (*receipt)(void *user, const char *id, struct dxr_receipt *out);
	//! Bytes of this asset already in the download cache (complete or partial).
	uint64_t (*cached_bytes)(void *user, const char *sha256, const char *file, uint64_t size);
	/*!
	 * Run (or answer from this run's cache) the `probe` rule @p rule of
	 * @p item: @ref dxr_probe_evaluate. NULL: probes are not run.
	 */
	void (*probe)(void *user,
	              const struct dxr_catalog *c,
	              const cJSON *item,
	              const cJSON *rule,
	              struct dxr_probe_result *out);

	/*!
	 * `--assume-runtime X.Y.Z`: answer as if this runtime version were the one
	 * installed, whatever the machine has. For a caller that is about to lay
	 * that runtime down itself (the runtime installer) and wants to know what
	 * is compatible with it. NULL = read the machine.
	 */
	const char *assume_runtime;
	//! `--assume-abi <class>=<major>`: the class ABI majors of the assumed runtime.
	struct
	{
		const char *item_class;
		int major;
	} assume_abi[8];
	int n_assume_abi;
};

/*
 * Catalog.
 */
struct dxr_catalog
{
	cJSON *doc;   //!< the document as fetched (what `dxr-get catalog` prints)
	cJSON *model; //!< schema-2 shape; == doc for schema 2, converted (and owned) for schema 1
	int schema;   //!< 1 or 2: what was fetched
	long long serial;
	const cJSON *items;
	const cJSON *publishers;
	const cJSON *revoked;
};

/*!
 * Parses a catalog body. Returns DXR_GET_OK, or DXR_GET_OFFLINE with @p err
 * filled when the document is unparsable, of an unknown schema, or expired
 * (an expired catalog is never an authority). The signature and the serial
 * are the caller's to check: they need the key list and the machine.
 */
int
dxr_catalog_parse(const char *body, size_t len, time_t now, struct dxr_catalog *c, char *err, size_t err_size);

void
dxr_catalog_free(struct dxr_catalog *c);

//! Item by `id` or by one of its `aliases`. NULL when unknown or of a class this build does not know.
const cJSON *
dxr_item_find(const struct dxr_catalog *c, const char *name);

const char *
dxr_item_id(const cJSON *item);

//! The name a schema-1 caller used: the first alias, else the id.
const char *
dxr_item_legacy_name(const cJSON *item);

const char *
dxr_item_label(const cJSON *item);

const char *
dxr_item_class(const cJSON *item);

//! The installable asset for this platform; NULL when absent or listing-only.
const cJSON *
dxr_item_asset(const cJSON *item);

const cJSON *
dxr_runtime_item(const struct dxr_catalog *c);

//! true for the classes the service or the runtime loads (everything but `app` and `sdk`).
bool
dxr_class_is_loaded(const char *item_class);

//! The badge a front end shows on a `research: true` item (conversion-provider-discovery.md §5.6.6).
#define DXR_RESEARCH_BADGE "Research preview (non-commercial)"

/*!
 * `research: true` (§5.6.6): the item installs only when named. Never in
 * `install --default` or an `ensure-for` hardware pass, never "recommended" or
 * "detected" in `list --json`, whatever else its entry says.
 */
bool
dxr_item_research(const cJSON *item);

//! Registry value holding the item's installed version. false when the catalog does not say.
bool
dxr_installed_path(const cJSON *item, char *out, size_t out_size);

//! Installed version: the catalog's rule, else the receipt. false when not installed (or unknowable).
bool
dxr_installed_version(const struct dxr_env *env, const cJSON *item, char *out, size_t out_size);

//! Prefix of a version source that names a dpkg package (`dpkg:<package>`) instead of a registry value.
#define DXR_DPKG_SOURCE "dpkg:"

/*!
 * Read the version a version source names: a registry value (`HKLM\...\Value`,
 * through `reg_sz`) or, for `dpkg:<package>`, the installed package's version
 * (through `pkg_version`). What @ref dxr_installed_path returns and a receipt's
 * `VersionPath` records. false when it reads nothing.
 */
bool
dxr_version_read(const struct dxr_env *env, const char *source, char *out, size_t out_size);

//! The runtime's own Debian package (scripts/package_deb_linux.sh).
#define DXR_RUNTIME_DEB_PACKAGE "displayxr-runtime"

/*!
 * The rules a `deb` asset obeys before anything is downloaded, and, with
 * @p file_package (the `Package:` field of the downloaded file; NULL before
 * the download), after: its `file` ends in `.deb`; `installed` is
 * `{kind: dpkg, package}`; an `uninstall` rule removes that same package; the
 * package is not the runtime's own (`displayxr-runtime`) unless the item is
 * the runtime; and the downloaded file is that package. DXR_GET_OK or
 * DXR_GET_VERIFY with the reason.
 */
int
dxr_deb_asset_rules(const cJSON *item, const cJSON *asset, const char *file_package, char *reason, size_t reason_size);

//! A Debian package name (policy 5.6.1): `[a-z0-9][a-z0-9+.-]+`, at most 100 characters.
bool
dxr_deb_package_ok(const char *name);

/*!
 * The version of @p package in the text of a dpkg status database
 * (`/var/lib/dpkg/status`), when a stanza for it says `Status: install ok
 * installed` (or any other selection with `ok installed`: `hold`, `deinstall`). The epoch (`1:`) is dropped, the Debian
 * revision kept (dxr_vercmp stops at '-'). false when it is not installed.
 */
bool
dxr_dpkg_status_version(const char *status, size_t len, const char *package, char *out, size_t out_size);

/*!
 * The Ed25519 key an asset of a platform with detached signatures must be
 * signed with: the asset's `signature` is `{ "kind": "ed25519", "key_id" }`,
 * and its item's publisher lists, for this platform, a signer
 * `{ "kind": "ed25519", "key_id", "public_key" }` with that key id. The key
 * id is recomputed from the public key (first 8 hex of its SHA-256) and must
 * match: the catalog's field is not trusted on its own. Returns DXR_GET_OK
 * with the raw key in @p pub and its id in @p key_id, or DXR_GET_VERIFY.
 */
int
dxr_asset_ed25519_key(const struct dxr_catalog *c,
                      const cJSON *item,
                      const cJSON *asset,
                      uint8_t pub[32],
                      char key_id[9],
                      char *reason,
                      size_t reason_size);

/*!
 * May this asset be installed? Checks, without touching the file: it is not
 * revoked, it carries a signature of this platform's kind (Windows:
 * Authenticode; Linux: a detached Ed25519 signature), its installer kind is
 * one this engine runs (`exe`; `deb`), and its signer is delegated to the
 * item's publisher. With @p actual_cn (Windows: the certificate subject
 * WinVerifyTrust reported) it also checks that the file was signed by exactly
 * that signer; the Linux file check is dxr_asset_verify_detached (get_sig.h).
 *
 * Returns DXR_GET_OK, DXR_GET_NOT_FETCHABLE (nothing installable here) or
 * DXR_GET_VERIFY (a trust rule refuses it); @p reason says why.
 */
int
dxr_asset_check(const struct dxr_catalog *c,
                const cJSON *item,
                const cJSON *asset,
                const char *actual_cn,
                char *reason,
                size_t reason_size);

/*!
 * Evaluates detect rules; true on the first match, with the evidence in @p why.
 * A `probe` rule is never run here: it needs the item it belongs to (whose
 * publisher's signers vouch for the program). @ref dxr_detect_item runs it.
 */
bool
dxr_detect_rules(const cJSON *rules, const struct dxr_env *env, bool high_only, char *why, size_t why_size);

/*
 * The `probe` detect kind (dxr-get.md § Detection): a small program the item's
 * publisher signed, run to ask the hardware itself whether a display it serves
 * is connected, for a machine where no EDID, USB or registry rule can tell yet
 * (nothing of the vendor's is installed). Rule shape:
 *
 *   { "kind": "probe", "version": "1.0.0", "timeout_s": 15, "confidence": "high",
 *     "note": "...", "assets": { "<platform>": { "file", "size", "sha256",
 *     "urls": [...], "signature": {...} }, ... } }
 *
 * `assets` is keyed by platform like an item's: `windows-x64`,
 * `windows-arm64` (Authenticode, the signer delegated to the item's
 * publisher for that key), `linux-x86_64` (Ed25519 by a key delegated to the
 * publisher, the signature carried inline as `signature.sig`), `macos-arm64`
 * (carried for the macOS bundle; no engine runs it). The program prints one
 * JSON object (schema 1) and exits 0 = found, 1 = none, 2 = busy (the
 * vendor's service holds the device), 3 = error.
 */
#define DXR_PROBE_MAX_DEVICES 8
//! The most stdout a probe may print; more is treated as bad output and the probe is stopped.
#define DXR_PROBE_MAX_OUTPUT (64u * 1024u)
#define DXR_PROBE_TIMEOUT_MIN_S 1u
#define DXR_PROBE_TIMEOUT_MAX_S 60u
#define DXR_PROBE_TIMEOUT_DEFAULT_S 15u
//! The largest probe file the engine downloads.
#define DXR_PROBE_MAX_SIZE (64.0 * 1024.0 * 1024.0)
#define DXR_PLATFORM_WINDOWS_ARM64 "windows-arm64"

struct dxr_probe_device
{
	char vid[8];
	char pid[8];
	char port[64];
	char serial[64];
	char product_code[32];
	char fw[32];
	bool identified; //!< false: the VID/PID matched but the identity read failed
};

enum dxr_probe_outcome
{
	DXR_PROBE_NOT_RUN = 0, //!< not evaluated in this run
	DXR_PROBE_FOUND,       //!< exit 0 and `leia: true`: a display was found
	DXR_PROBE_NONE,        //!< exit 1: none connected
	DXR_PROBE_BUSY,        //!< exit 2 / `busy: true`: the vendor's service holds the device
	DXR_PROBE_FAILED,      //!< exit 3, or any other exit code, or an answer that contradicts its exit code
	DXR_PROBE_TIMEOUT,     //!< still running after `timeout_s`: stopped
	DXR_PROBE_BAD_OUTPUT,  //!< not one schema-1 JSON object, or more than DXR_PROBE_MAX_OUTPUT
	DXR_PROBE_UNAVAILABLE, //!< not run: no build here, offline, refused by a trust rule, or not started
};

struct dxr_probe_result
{
	enum dxr_probe_outcome outcome;
	int exit_code;     //!< -1 when it did not exit by itself
	char platform[32]; //!< the asset that was chosen, "" when none
	char version[32];  //!< the probe's own `probe` field
	int n_devices;
	struct dxr_probe_device devices[DXR_PROBE_MAX_DEVICES];
	char reason[256]; //!< one line: why it did not match (or what it found)
};

//! "found", "none", "busy", "failed", "timeout", "bad_output", "unavailable", "not_run".
const char *
dxr_probe_outcome_name(enum dxr_probe_outcome o);

struct dxr_probe_rule
{
	const cJSON *assets;
	unsigned timeout_s;
	bool high;
	const char *note;
};

//! A well-formed `probe` rule: an `assets` object and, when given, `timeout_s` within bounds. false: no match.
bool
dxr_probe_rule_parse(const cJSON *rule, struct dxr_probe_rule *out);

/*!
 * The asset keys of a probe rule this engine runs, best first: Windows on an
 * ARM64 machine `windows-arm64` then `windows-x64` (it runs emulated);
 * Windows x64 `windows-x64`; Linux `linux-x86_64`. Returns how many.
 */
int
dxr_probe_platforms(bool native_arm64, const char **out, int max);

/*!
 * May this probe asset be run? Well-formed (file, size, sha256, https urls),
 * not revoked, and signed in this platform's way by a signer the catalog
 * delegates to @p item's publisher for @p platform. With @p actual_cn
 * (Windows) also that the file's Authenticode signer is that one.
 * DXR_GET_OK or DXR_GET_VERIFY, the reason in @p reason.
 */
int
dxr_probe_asset_check(const struct dxr_catalog *c,
                      const cJSON *item,
                      const cJSON *asset,
                      const char *platform,
                      const char *actual_cn,
                      char *reason,
                      size_t reason_size);

/*!
 * What a probe's run means. @p out / @p len: its stdout (need not be
 * terminated); @p truncated: it printed more than DXR_PROBE_MAX_OUTPUT;
 * @p timed_out: it was stopped. Fills outcome, exit code, version and devices.
 */
void
dxr_probe_parse_output(
    const char *out, size_t len, bool truncated, bool timed_out, int exit_code, struct dxr_probe_result *r);

/*!
 * What the machine does for a probe: get_main.c gives the real one; the unit
 * tests give fakes.
 */
struct dxr_probe_ops
{
	void *user;
	bool native_arm64;
	/*!
	 * Download the asset (or find it in the cache) and check its size,
	 * SHA-256 and, where the platform checks it at rest, its signature.
	 */
	int (*fetch)(void *user,
	             const struct dxr_catalog *c,
	             const cJSON *item,
	             const cJSON *asset,
	             const char *platform,
	             char *reason,
	             size_t reason_size);
	/*!
	 * Run what fetch verified, hidden, stdout captured (at most @p max_out
	 * bytes, else @p truncated and stopped), stopped after @p timeout_ms. The
	 * file is checked again against @p asset's SHA-256 and, on Windows, its
	 * Authenticode signer against @p signer, immediately before it starts.
	 * DXR_GET_OK when it ran (whatever it exited with); DXR_GET_VERIFY or
	 * DXR_GET_CHILD (not started) otherwise.
	 */
	int (*run)(void *user,
	           const cJSON *asset,
	           const char *signer,
	           unsigned timeout_ms,
	           char *out,
	           size_t max_out,
	           size_t *out_len,
	           bool *truncated,
	           bool *timed_out,
	           int *exit_code,
	           char *reason,
	           size_t reason_size);
};

/*!
 * Choose the asset for this machine, check it, fetch it, run it and read its
 * answer. Never fails: every problem is an outcome with a reason.
 */
void
dxr_probe_evaluate(const struct dxr_catalog *c,
                   const cJSON *item,
                   const cJSON *rule,
                   const struct dxr_probe_ops *ops,
                   struct dxr_probe_result *r);

/*!
 * Is @p outcome an answer about the hardware (FOUND or NONE), as opposed to a
 * probe that could not tell (busy, failed, timeout, bad output, unavailable)?
 */
bool
dxr_probe_definitive(enum dxr_probe_outcome outcome);

#define DXR_PROBE_CACHE_SLOTS 4
//! A probe that could not tell is run at most this many times per rule per invocation.
#define DXR_PROBE_MAX_ATTEMPTS 2

/*!
 * The results of one invocation, by rule. A definitive answer is kept for the
 * rest of the invocation; an indefinite one (busy, error, timeout, ...) is not
 * trusted as an answer, so a later question runs the probe again, at most
 * DXR_PROBE_MAX_ATTEMPTS times in all (a hung probe must not cost a run its
 * timeout once per question). Nothing is kept on disk.
 */
struct dxr_probe_cache
{
	int n;
	struct
	{
		const cJSON *rule; //!< the catalog's rule object (the catalog outlives the cache)
		const char *item_id;
		int attempts;
		struct dxr_probe_result result; //!< the last result
	} slot[DXR_PROBE_CACHE_SLOTS];
};

/*!
 * @ref dxr_probe_evaluate through @p cache: returns the kept answer, or runs
 * the probe. Returns true when the probe was run by this call.
 */
bool
dxr_probe_cached(struct dxr_probe_cache *cache,
                 const struct dxr_catalog *c,
                 const cJSON *item,
                 const cJSON *rule,
                 const struct dxr_probe_ops *ops,
                 struct dxr_probe_result *r);

/*!
 * May verb @p cmd run a probe? `--no-probe` never; `list` and `outdated` only
 * with an explicit `--probe` (front ends call them often, and they decide
 * nothing); the deciding verbs (`plan`, `ensure-for`, `install`) and
 * `detect` by default.
 */
bool
dxr_probe_verb_allowed(const char *cmd, bool explicit_probe, bool no_probe);

//! The evidence line of a FOUND result: the product codes, serials and VID:PIDs it named.
void
dxr_probe_evidence(const struct dxr_probe_result *r, const char *note, bool high, char *why, size_t why_size);

//! A result as `detect --json` reports it (`ran`, `outcome`, `exit_code`, `devices`, ...).
cJSON *
dxr_probe_result_json(const struct dxr_probe_result *r);

/*!
 * An item's detect rules: every cheap rule first (@ref dxr_detect_rules);
 * only when none of them matched, its `probe` rules, through `env->probe`.
 * So a probe never runs when the item's EDID, USB or registry evidence
 * already matched. Use this for an item; @ref dxr_detect_rules for an
 * external prerequisite (a probe there is never run).
 */
bool
dxr_detect_item(const struct dxr_catalog *c,
                const cJSON *item,
                const struct dxr_env *env,
                bool high_only,
                char *why,
                size_t why_size);

/*!
 * The machine setting that keeps every external prerequisite already on the
 * machine as it is: a DWORD, non-zero = keep (dxr-get.md § Replacing an
 * existing prerequisite). For a test machine that runs another edition of a
 * prerequisite on purpose. Windows only: the POSIX engine has no such setting (it reads no registry).
 */
#define DXR_KEEP_PREREQS_KEY "HKLM\\SOFTWARE\\DisplayXR\\Catalog"
#define DXR_KEEP_PREREQS_VALUE "KeepExistingPrerequisites"

//! true when the machine opted out of replacing existing prerequisites (@ref DXR_KEEP_PREREQS_KEY).
bool
dxr_keep_existing_prereqs(const struct dxr_env *env);

/*!
 * Is the copy of external prerequisite @p ext that is on this machine one the
 * catalog replaces with @p asset (component-catalog.md § Requires, `replace`)?
 * true only when everything is established: the entry carries a `replace`
 * rule, the installed version is readable at the asset's `installed.path` and
 * is not newer than the asset's `version` (equal is replaced: two editions
 * can share a number), and one `replace.when` group holds in full. Anything
 * that cannot be read counts against replacing. @p installed (optional)
 * receives the installed version, @p why the evidence.
 *
 * The machine setting (@ref dxr_keep_existing_prereqs) is not looked at here.
 */
bool
dxr_external_replaceable(const cJSON *ext,
                         const cJSON *asset,
                         const struct dxr_env *env,
                         char *installed,
                         size_t installed_size,
                         char *why,
                         size_t why_size);

/*!
 * A newer public build of a present external prerequisite (component-catalog.md
 * § Requires, `update`; ADR-064 §6 Amendment 3).
 */
struct dxr_external_offer
{
	const char *build;                         //!< the catalog's build, whole
	char installed[128];                       //!< the build on this machine, whole
	char build_label[48], installed_label[48]; //!< `0.5.2-rc8`, for a person
	char dir[300];                             //!< where its files are
	bool incomplete;                           //!< an update of it was started on this machine and never verified
};

/*!
 * Does the catalog have a newer build of external prerequisite @p ext than the
 * one on this machine? true only when everything is established: the entry
 * carries an `update` rule whose `when` holds in full (so an edition it does
 * not name is never offered one), the directory is readable, both builds
 * parse, and the catalog's is newer (get_update.h) -- or is the same one and
 * its last update did not finish. Equal, older, a branch build, anything
 * without a defined order: false.
 *
 * The machine setting (@ref dxr_keep_existing_prereqs) is not looked at here.
 */
bool
dxr_external_update(const cJSON *ext, const cJSON *asset, const struct dxr_env *env, struct dxr_external_offer *o);

/*
 * Plan.
 */
enum dxr_state
{
	DXR_ST_OK,
	DXR_ST_MISSING,
	DXR_ST_TOO_OLD,
	DXR_ST_NOT_FETCHABLE,
	DXR_ST_INCOMPATIBLE,
};

enum dxr_step_kind
{
	DXR_STEP_ITEM,
	DXR_STEP_EXTERNAL, //!< an external prerequisite that carries its own installer asset
};

struct dxr_step
{
	enum dxr_step_kind kind;
	const cJSON *item;   //!< the catalog item (for an external step: the item that requires it)
	const cJSON *asset;  //!< what would be fetched; NULL when nothing is
	char component[128]; //!< schema-1 name (or the prerequisite's name)
	char id[96];
	char label[128];
	char installed[64]; //!< "" when absent
	enum dxr_state state;
	char required[64]; //!< ">=X.Y.Z", "" when none
	const char *target;
	double size;     //!< bytes of the asset
	double download; //!< bytes still to fetch (size minus what the cache holds)
	bool needed;     //!< false for a detected-hardware item: its failure does not fail the plan
	bool is_target;  //!< the item `install` was asked for
	bool current;    //!< installed at exactly the catalog's version
	bool rebuild;    //!< same version, different asset hash than the one installed
	bool replace;    //!< an external step that replaces the copy on the machine (`replace` rule)
	bool update;     //!< an external step that updates it (`update` rule): run through dxr_update_run
	bool left_for_acceptance; //!< not needed, left out: a prerequisite's licence is not accepted
	int hash_match;  //!< -1 unknown (no receipt), 0 differs, 1 equal
	int prereq;      //!< an external step: its index in dxr_plan::prereqs (-1: not recorded). Unused otherwise
	char reason[320];
};

//! What a plan does with an external prerequisite (`action` in `list` / `plan --json`).
enum dxr_prereq_action
{
	DXR_PRE_NONE,    //!< nothing: present and kept, or the item is not being installed
	DXR_PRE_INSTALL, //!< absent: its installer runs before the item's
	DXR_PRE_UPDATE,  //!< present, and replaced or updated: its installer runs before the item's
	DXR_PRE_KEEP,    //!< present and replaceable, but the machine setting keeps it as it is
};

struct dxr_prereq
{
	char name[128];
	char for_id[128];
	bool met;
	bool installable; //!< carries an asset for this platform
	bool replaceable; //!< present, and the catalog would replace it (whether or not this plan does)
	enum dxr_prereq_action action;
	char info_url[512];
	char terms_url[512]; //!< the licence of the build `asset` installs (its installer runs silently)
	char terms_sha256[65]; //!< SHA-256 of the licence text at `terms_url`, as the catalog names it
	double terms_size;     //!< its size in bytes, 0 when the catalog does not say
	//! The licence of exactly that text is accepted: passed on this run, or recorded on this machine.
	bool terms_accepted;
	bool accepted_now; //!< accepted by an `--accept-license` of this run (evidence is written when it installs)
	//! `action` is install or update, the entry has terms, and they are not accepted: the plan stops (exit 44).
	bool needs_acceptance;
	char evidence[256];
	char notice[512]; //!< the catalog's `replace.notice`, shown before a present copy is replaced
	//! Present, and the catalog has a newer build (whether or not this plan installs it): @ref offer.
	bool updatable;
	struct dxr_external_offer offer;
	double update_size, update_download;
	//! Missing, and its vendor's own installer can be run here on request (`vendor-setup`). Never part of a
	//! plan: `installable` stays false and `action` none, so no setup program starts it.
	bool has_vendor_setup;
	struct dxr_vendor_setup vendor_setup;
};

enum dxr_plan_mode
{
	DXR_PLAN_ENSURE,  //!< the prerequisites of X (the caller installs X itself), plus detected hardware items
	DXR_PLAN_INSTALL, //!< X and its prerequisites
};

//! One `--accept-license <name>=<sha256>`: the caller's user accepted the licence text with that hash.
struct dxr_acceptance
{
	char name[128];
	char sha256[65]; //!< lowercase
};

/*!
 * Parse `<name>=<sha256>` (split at the last '='; 64 hex digits, any case).
 * False when malformed.
 */
bool
dxr_acceptance_parse(const char *arg, struct dxr_acceptance *out);

/*!
 * Where the evidence of an accepted licence is kept, per machine:
 * `HKLM\SOFTWARE\DisplayXR\Catalog\AcceptedTerms\<name>`, REG_SZ values
 * Sha256, Url, AcceptedAt, AcceptedBy, FrontEnd, ForItem, Version (dxr-get.md
 * § Third-party licence acceptance). Not a receipt: it has no `Version` of a
 * DisplayXR item, so the receipt reader skips it.
 */
#define DXR_ACCEPTED_TERMS_KEY "SOFTWARE\\DisplayXR\\Catalog\\AcceptedTerms"

//! true when the prerequisite name can be a registry key name (no backslash, no control character, < 128).
bool
dxr_terms_name_ok(const char *name);

/*!
 * Is the licence of @p name, text @p sha256, accepted? By an entry of
 * @p accepted (case-insensitive name, any-case hash), or by the evidence
 * recorded on this machine (`Sha256` under @ref DXR_ACCEPTED_TERMS_KEY, read
 * through @p env). @p now (optional): true when it was an entry of @p accepted.
 */
bool
dxr_terms_accepted(const struct dxr_env *env,
                   const struct dxr_acceptance *accepted,
                   int n_accepted,
                   const char *name,
                   const char *sha256,
                   bool *now);

/*!
 * Who accepted a licence, as the engine itself establishes it (never from the
 * caller's word, nor from environment variables): the user signed in to an
 * interactive Windows session. One candidate session, as the OS reports it.
 */
struct dxr_session_user
{
	bool known;       //!< the session and its user could be read
	uint32_t session; //!< its id; 0 is the services session, which has no interactive user
	char user[300];   //!< `DOMAIN\user` signed in to it; empty: nobody
};

/*!
 * Pick the user an acceptance is recorded for. @p own: the session this
 * process runs in (the front end's, when it started the engine elevated: an
 * over-the-shoulder UAC prompt still runs in the signed-in user's session).
 * Returns how it was found: "session" (@p out gets `DOMAIN\user`, @p session
 * its session), or "flag" when the engine runs in no interactive session (a
 * service or deployment tool, SYSTEM in session 0): nobody was shown the text
 * by this engine, the acceptance came on the command line
 * (`--accept-license`) from whoever started it, and @p out is empty -- the
 * caller records the account the engine runs as instead. The user at the
 * console is never named: they did nothing.
 */
const char *
dxr_accepter_pick(const struct dxr_session_user *own, char *out, size_t cap, uint32_t *session);

/*!
 * The file name of the kept copy of an accepted licence text, under
 * `%ProgramData%\DisplayXR\Catalog\AcceptedTerms`: `<sha256>.txt`, the hash in
 * lowercase. False when @p sha256 is not 64 hex digits.
 */
bool
dxr_terms_copy_name(const char *sha256, char *out, size_t cap);

/*!
 * Whether external requirement @p req of item @p item_id is on this machine:
 * its `detect` rules, and for a prerequisite with a compiled vendor rule that
 * Windows does not say its service is absent (dxr_vendor_rule::service).
 */
bool
dxr_external_present(const char *item_id, const cJSON *req, const struct dxr_env *env, char *why, size_t why_size);

/*!
 * `dxr-get vendor-setup <id>`: the compiled rule's own item and prerequisite
 * in the catalog, checked (dxr_vendor_setup_read). @p req_out gets the
 * requirement, for its `detect` rules. false with @p why.
 */
bool
dxr_find_vendor_setup(const struct dxr_catalog *c,
                      const char *id,
                      struct dxr_vendor_setup *out,
                      const cJSON **req_out,
                      char *why,
                      size_t n);

/*!
 * `dxr-get terms <name>`: the first external prerequisite in the catalog
 * whose `name` is @p name (case-insensitive) and that names its licence
 * (`terms_url`). NULL when none does.
 */
const cJSON *
dxr_find_terms(const struct dxr_catalog *c, const char *name);

//! What `dxr-get terms <name> --json` reports about one licence text.
struct dxr_terms_report
{
	const char *name, *url, *sha256; //!< as the catalog names them (sha256 may be NULL)
	double size;                     //!< `terms_size`, 0 when the catalog gives none
	const char *actual_sha256;       //!< the hash of the bytes fetched; NULL or "" when none were
	int fetched;                     //!< fetch + hash check: DXR_GET_OK only when the bytes match
	int code;                        //!< the command's result: also not OK when the text cannot be shown
	bool recorded;                   //!< this machine holds an acceptance record for @ref sha256
	const char *bytes_base64;        //!< the fetched bytes, NULL when none
	const char *encoding;            //!< the encoding found, NULL when not displayable
	const char *display_error;       //!< why the bytes cannot be shown, NULL when they can
};

/*!
 * The `terms --json` document. `accepted` is true only when the text was
 * fetched, matches the catalog's hash and can be shown (@ref code is OK) AND a
 * record of accepting that hash exists: a record never reads as "accepted"
 * next to a text nobody can verify, so no front end shows it so. `recorded`
 * carries the bare record for diagnosis.
 */
cJSON *
dxr_terms_report_json(const struct dxr_terms_report *r);

struct dxr_plan_opts
{
	/*!
	 * `--no-runtime`: never install or upgrade the runtime itself. A plan that
	 * would need to is refused (DXR_GET_INCOMPATIBLE) instead. For the runtime
	 * installer, which must not start a second runtime installer inside itself.
	 */
	bool no_runtime;
	//! `--accept-license`: the licences the caller's user accepted on this run.
	const struct dxr_acceptance *accepted;
	int n_accepted;
	/*!
	 * `install <id>`: also install a MISSING external prerequisite of a named
	 * item that is itself current (an installable one, through the licence gate),
	 * so "accept the licence later" can install what was declined. A present
	 * copy is not replaced on the way: that is the item's own install or update.
	 */
	bool prereqs_of_current;
	/*!
	 * `install <id> --again`: run the named item's own installer once more although
	 * it is current: the same verified package, over itself. For an installer that
	 * sets up something another program has put back since. Never a downgrade, never
	 * the runtime, and nothing but the named item.
	 */
	bool again;
	/*!
	 * `install <id> --update-prerequisites`: also update a present prerequisite
	 * of which the catalog has a newer build. Never without being asked: a setup
	 * program, `--default` and a plain `install` leave it and only report it.
	 */
	bool update_prereqs;
};

struct dxr_plan
{
	const char *for_name;
	int schema;
	struct dxr_step steps[DXR_MAX_STEPS];
	int n;
	struct dxr_prereq prereqs[DXR_MAX_PREREQS];
	int n_prereqs;
	/*!
	 * DXR_GET_OK, DXR_GET_NOT_FETCHABLE (a needed component cannot be had) or
	 * DXR_GET_INCOMPATIBLE (a needed item's runtime range or class ABI
	 * excludes this machine's runtime).
	 */
	int gate;
	char gate_reason[320];
	double total_size;
	double total_download;
	int todo; //!< steps that need an installer run
	//! Needed prerequisites whose licence is not accepted: the plan does not run (exit 44).
	int needs_acceptance;
	//! `install --default`: items left out of the set because a prerequisite's licence is not accepted.
	int skipped_for_acceptance;
	//! The named item is current and the plan's work is only its prerequisites (plan JSON `prerequisites_only`).
	bool prerequisites_only;
};

void
dxr_make_plan(const struct dxr_catalog *c,
              const struct dxr_env *env,
              const char *for_name,
              const char *min_runtime,
              enum dxr_plan_mode mode,
              const struct dxr_plan_opts *opts,
              struct dxr_plan *p);

/*!
 * `install --default`: the catalog's recommended set plus every item whose
 * detect rules match this machine with high confidence, and what they
 * require. Each candidate is judged on its own first: one that cannot be
 * installed here (not compatible, nothing fetchable) is listed as skipped
 * and does not fail the others. The runtime item itself is never selected.
 */
void
dxr_make_default_plan(const struct dxr_catalog *c,
                      const struct dxr_env *env,
                      const struct dxr_plan_opts *opts,
                      struct dxr_plan *p);

static inline bool
dxr_step_needs_work(const struct dxr_step *s)
{
	return s->state == DXR_ST_MISSING || s->state == DXR_ST_TOO_OLD;
}

//! Caller frees with cJSON_free().
char *
dxr_plan_json(const struct dxr_plan *p);

void
dxr_plan_text(const struct dxr_plan *p, FILE *out);

/*
 * Inventory.
 */

/*!
 * `list`: every catalog item with its installed state, what installing it
 * would download, whether it is compatible with this machine's runtime, and
 * whether its detect rules match. @p outdated_only: `outdated`.
 * @p fixed_runtime: judge compatibility against the runtime as it is (or as
 * assumed), without counting on an upgrade of it.
 */
cJSON *
dxr_list_catalog(const struct dxr_catalog *c, const struct dxr_env *env, bool outdated_only, bool fixed_runtime);

/*!
 * `list --installed`: the receipts, no catalog needed. Each row carries the
 * receipt's `version` (what was installed) and, when the receipt recorded where
 * the component keeps its version and @p env can read it, `installed`: that
 * value now, or null when it is gone (removed by the component's own
 * uninstaller, which leaves the receipt behind).
 */
cJSON *
dxr_list_receipts(const struct dxr_env *env, const struct dxr_receipt *r, int n);

/*!
 * May `uninstall` run? @p r is the item's receipt (NULL: none), @p all every
 * receipt on the machine. Returns DXR_GET_OK, or the exit code with @p result
 * (the `--json` result word) and @p detail (what to do instead).
 *
 * Order: what elevation cannot fix first (no receipt: 42; no uninstall
 * command, or required by another installed item: 43), then elevation (50).
 * A caller is only told to elevate when elevating is all that is missing.
 */
int
dxr_uninstall_check(const struct dxr_receipt *r,
                    const struct dxr_receipt *all,
                    int n,
                    bool elevated,
                    const char **result,
                    char *detail,
                    size_t detail_size);

/*
 * Several items in one `install` / `uninstall` (so a front end asks for
 * elevation once). Each item is judged and run alone, in the order given:
 * one that cannot be installed or removed is reported and skipped, and the
 * rest proceed. One item on the command line is the single-item verb, with
 * its output unchanged.
 */

//! Most items one `install` / `uninstall` accepts.
#define DXR_MAX_IDS 32

//! What `install` does with a plan, before any download. The order is the single-item verb's.
enum dxr_install_verdict
{
	DXR_INSTALL_PROCEED, //!< run the plan
	//! run the plan: the named item is current, only a missing prerequisite is installed
	DXR_INSTALL_PREREQS_ONLY,
	DXR_INSTALL_NOTHING,          //!< nothing to do: exit 0
	DXR_INSTALL_INCOMPATIBLE,     //!< exit 41
	DXR_INSTALL_NEEDS_ACCEPTANCE, //!< exit 44
	DXR_INSTALL_NEEDS_ADMIN,      //!< exit 50
	DXR_INSTALL_NOT_FETCHABLE,    //!< exit 40
};

/*!
 * Judge an `install` plan: not compatible (41) first, then nothing to do (0),
 * then a licence that is not accepted (44: a front end asks its user before it
 * asks for elevation), then elevation (50), then not fetchable (40). Elevation is asked for before
 * "not fetchable" is reported; that is the single-item verb's order and
 * deployed callers know it.
 */
enum dxr_install_verdict
dxr_install_judge(const struct dxr_plan *p, bool elevated);

/*!
 * The result word of one item of a several-item `install`: `installed`,
 * `nothing_to_do`, `incompatible`, `needs_acceptance`, `needs_elevation`, `not_fetchable`, or
 * `failed` (the plan ran and ended with @p code != 0).
 */
const char *
dxr_install_result_word(enum dxr_install_verdict v, int code);

/*!
 * One entry of a several-item `install --json`: `{"id","exit","result","plan"}`.
 * @p plan_json is the item's plan as @ref dxr_plan_json printed it (NULL: no
 * `plan` key).
 */
cJSON *
dxr_install_item_json(const char *id, int code, const char *result, const char *plan_json);

/*!
 * The document of a several-item `install` / `uninstall --json`:
 * `{"exit": <the first item exit code that is not 0, else 0>, "items": [...]}`.
 * Takes ownership of @p items; @p out_exit (optional) gets `exit`.
 */
cJSON *
dxr_multi_json(cJSON *items, int *out_exit);

//! Ids (from @p all) whose receipts say they required @p id. Returns the count, names in @p out.
int
dxr_receipt_dependents(const struct dxr_receipt *all, int n, const char *id, char *out, size_t out_size);

/*
 * Text that came from the command line or the environment.
 *
 * dxr-get may run elevated on behalf of a caller that is not, and what it
 * logs is read back by that caller's front end one line at a time. No
 * argument may therefore carry a control character (a newline in an item id
 * would forge a `result:` line), and nothing that is logged may either.
 */

//! true when @p arg holds no ASCII control character (0x00-0x1F, 0x7F). Bytes of a UTF-8 sequence pass.
bool
dxr_arg_ok(const char *arg);

/*!
 * Make @p text safe to log, in place: every ASCII control character except
 * the line feed and the tab becomes `?`. The length does not change.
 */
void
dxr_log_sanitize(char *text);

//! The verification-weakening switches a run honours. All false in every build that ships.
struct dxr_dev_switches
{
	bool no_verify_catalog; //!< `--no-verify-catalog` with `DXR_GET_DEV=1`: the catalog signature is not checked
	bool allow_unsigned;    //!< `DXR_GET_ALLOW_UNSIGNED=1`: the Authenticode check of a download is skipped
};

/*!
 * Decide which switches apply. They exist only in a TEST ROOT KEY build
 * (@p test_build; CMake DXR_GET_TEST_ROOT_KEY), which is never installed,
 * never attached to a release, and prints a banner on every run. In every
 * other build the environment variables are ignored and the argument is a
 * usage error: a signed dxr-get.exe is started elevated behind a consent
 * prompt that shows its publisher, and nothing the calling user can set may
 * make it install something the signed catalog does not name.
 *
 * Returns false (usage error, @p why says which) when `--no-verify-catalog`
 * was given and cannot be honoured. @p ignored (optional) gets a note when an
 * environment switch was set and ignored, else an empty string.
 */
bool
dxr_dev_switches_resolve(bool test_build,
                         bool arg_no_verify,
                         bool env_dev,
                         bool env_allow_unsigned,
                         struct dxr_dev_switches *out,
                         char *why,
                         size_t why_size,
                         char *ignored,
                         size_t ignored_size);

#ifdef __cplusplus
}
#endif
