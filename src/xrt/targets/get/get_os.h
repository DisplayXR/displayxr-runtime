// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get: what the machine does for the engine (ADR-064 step 5).
 *
 * get_main.c holds the verbs and the order of work, the same on every
 * platform; get_core.c holds every decision. What differs per platform is
 * here, behind one interface:
 *
 * - elevation: Windows an elevated token (IsUserAnAdmin); Linux root (euid 0).
 * - download cache: Windows `%ProgramData%\DisplayXR\Downloads`; Linux
 *   `/var/cache/displayxr/catalog` (root, 0755), `~/.cache/displayxr/catalog`
 *   for a non-root `fetch`.
 * - receipts: Windows `HKLM\Software\DisplayXR\Catalog\<id>`; Linux
 *   `/var/lib/displayxr/catalog/<id>.json`.
 * - catalog serials: Windows `HKLM\SOFTWARE\DisplayXR\Update`; Linux
 *   `/var/lib/displayxr/catalog/<name>.serial`.
 * - who signed a download: Windows Authenticode (WinVerifyTrust); Linux the
 *   detached Ed25519 `.sig` (get_sig.h), then the file's own `Package:`.
 * - installer: Windows the asset's `exe` with its `args`; Linux `apt-get
 *   install` of the local `.deb`.
 * - uninstall: Windows the recorded command line; Linux `apt-get remove -y
 *   <package>` (fixed argv).
 * - the service around loaded classes: Windows stopped and restarted; Linux
 *   left alone (a per-user unit; see dxr-get.md).
 *
 * Every wait is bounded; nothing here goes through a shell.
 */

#pragma once

#include "get.h"
#include "get_core.h"
#include "get_vendor_setup.h"

#ifdef __cplusplus
extern "C" {
#endif

//! The longest path the engine builds, in dxr_pchar units.
#ifdef _WIN32
#define DXR_PATH_MAX 260 // MAX_PATH
#else
#define DXR_PATH_MAX 4096
#endif

//! The verbs (get_main.c). Each platform's main() hands it the arguments as UTF-8.
int
dxr_main(int argc, char **argv);

//! The process may install and remove: an elevated token, or root.
bool
dxr_os_is_admin(void);

//! Pause the calling thread.
void
dxr_os_sleep_ms(unsigned ms);

/*
 * Files.
 */

//! The download cache. @p create makes it (root-owned on Linux; false when it cannot be trusted).
bool
dxr_os_downloads_dir(dxr_pchar *out, size_t cap, bool create);

//! `<dir>/<sha256>-<file><suffix>` (suffix "" or ".part").
void
dxr_os_asset_path(
    dxr_pchar *out, size_t cap, const dxr_pchar *dir, const char *sha, const char *file, const char *suffix);

//! A directory named on the command line (`fetch --out`), made if absent.
bool
dxr_os_out_dir(const char *utf8, dxr_pchar *out, size_t cap);

uint64_t
dxr_os_file_size(const dxr_pchar *path);

bool
dxr_os_path_exists(const dxr_pchar *path);

void
dxr_os_delete(const dxr_pchar *path);

//! Rename, replacing @p to.
bool
dxr_os_rename(const dxr_pchar *from, const dxr_pchar *to);

//! A catalog file named on the command line (UTF-8), at most 8 MB. The caller frees @p out.
bool
dxr_os_read_whole_file(const char *utf8_path, char **out, size_t *len);

/*
 * Machine state.
 */

//! The receipt of @p id. false when there is none.
bool
dxr_os_receipt_read(const char *id, struct dxr_receipt *r);

bool
dxr_os_receipt_write(const struct dxr_receipt *r);

void
dxr_os_receipt_delete(const char *id);

int
dxr_os_receipts_all(struct dxr_receipt *out, int max);

//! The highest catalog serial accepted under @p name (`CatalogSerial`, `CatalogSerialV2`); false when none.
bool
dxr_os_serial_read(const char *name, long long *out);

//! Remember @p v under @p name. Best effort: a process that may not write it leaves it.
void
dxr_os_serial_write(const char *name, long long v);

/*!
 * Fill the platform's half of @p env: what it reads the machine with
 * (registry and services on Windows; files and dpkg on Linux). get_main.c
 * fills the rest (EDID / USB evidence, receipts, the download cache).
 */
void
dxr_os_env_init(struct dxr_env *env);

/*
 * The asset.
 */

/*!
 * Who signed the file at @p path, after its size and SHA-256 matched: the
 * Authenticode signer (Windows), or the detached Ed25519 signature fetched
 * next to the asset (Linux), checked against the catalog's delegation.
 * @p allow_unsigned: a test-root-key build's DXR_GET_ALLOW_UNSIGNED, which
 * skips this check. Returns DXR_GET_OK, DXR_GET_VERIFY or DXR_GET_DOWNLOAD
 * (the signature could not be fetched for a network reason).
 */
int
dxr_os_verify_signature(const struct dxr_catalog *c,
                        const cJSON *item,
                        const cJSON *asset,
                        const dxr_pchar *path,
                        const char *name,
                        bool allow_unsigned);

/*!
 * Run the asset's installer on the verified file and wait a bounded time.
 * @p reinstall: the same version is installed again (a rebuild).
 */
int
dxr_os_run_installer(const char *name, const dxr_pchar *path, const cJSON *asset, bool reinstall);

//! The command the receipt records, read now from where the asset's `uninstall` rule points. "" when none.
void
dxr_os_uninstall_command(const cJSON *asset, char *out, size_t cap);

//! Run a recorded uninstall command and wait a bounded time.
int
dxr_os_run_uninstaller(const char *name, const char *command);

/*
 * The `probe` detect rule (get_core.h, dxr-get.md § Detection).
 */

//! Windows: the machine is ARM64 (whatever this process is). Elsewhere false.
bool
dxr_os_native_arm64(void);

/*!
 * What can be checked of a downloaded probe at rest, after its size and
 * SHA-256 matched: Linux, the inline detached Ed25519 signature
 * (`signature.sig`) by a key delegated to @p item's publisher. Windows checks
 * the Authenticode signer in @ref dxr_os_probe_run instead, on the bytes it
 * is about to start. DXR_GET_OK or DXR_GET_VERIFY.
 */
int
dxr_os_probe_verify(const struct dxr_catalog *c,
                    const cJSON *item,
                    const cJSON *asset,
                    const dxr_pchar *path,
                    bool allow_unsigned,
                    char *reason,
                    size_t reason_size);

/*!
 * Start the verified probe at @p path hidden, with no arguments, its stdout
 * captured through a pipe (at most @p max_out bytes: more sets @p truncated
 * and stops it) and stdin / stderr on the null device, and stop it (and
 * anything it started) after @p timeout_ms. Immediately before it starts,
 * the bytes it runs from are hashed again against @p asset's `sha256` and,
 * on Windows, their Authenticode signer must be @p signer (unless
 * @p allow_unsigned, a test-root-key build). Elevated on Windows, it runs
 * from a copy in a directory only administrators may write.
 * DXR_GET_OK when it ran, whatever its exit code; DXR_GET_VERIFY or
 * DXR_GET_CHILD (could not start) otherwise, the reason in @p reason.
 */
int
dxr_os_probe_run(const dxr_pchar *path,
                 const cJSON *asset,
                 const char *signer,
                 bool allow_unsigned,
                 unsigned timeout_ms,
                 char *out,
                 size_t max_out,
                 size_t *out_len,
                 bool *truncated,
                 bool *timed_out,
                 int *exit_code,
                 char *reason,
                 size_t reason_size);

/*
 * Third-party licence acceptance (dxr-get.md § Third-party licence acceptance).
 * Windows keeps the evidence of an acceptance; no other platform does yet, so
 * there a prerequisite that names a licence is refused (exit 44), never
 * installed without it.
 */

//! This platform can keep the evidence of an accepted licence. false: refuse what needs one.
bool
dxr_os_terms_supported(void);

/*!
 * Keep a copy of the accepted licence text @p text (@p len bytes, SHA-256
 * @p sha256) before anything is installed: Windows
 * `%ProgramData%\DisplayXR\Catalog\AcceptedTerms\<sha256>.txt` under a
 * restricted ACL (get_terms_store.h). @p path_out gets its path (UTF-8).
 * false with @p why when it cannot be kept, and always where
 * dxr_os_terms_supported() is false.
 */
bool
dxr_os_terms_keep_copy(
    const char *sha256, const void *text, size_t len, char *path_out, size_t path_cap, char *why, size_t why_cap);

//! What an acceptance given on this run is recorded with (all UTF-8; NULL or "" when not known).
struct dxr_terms_evidence
{
	const char *name;        //!< the prerequisite's name (dxr_terms_name_ok)
	const char *sha256;      //!< of the accepted text
	const char *url;         //!< where the text is
	const char *text_path;   //!< the kept copy (dxr_os_terms_keep_copy)
	const char *accepted_at; //!< UTC, ISO 8601
	const char *front_end;   //!< `--front-end`
	const char *claimed_by;  //!< `--accepted-by`: the front end's word for who accepted, recorded apart
	const char *for_item;    //!< the item that needed the prerequisite
	const char *version;     //!< the version of the prerequisite installed
};

/*!
 * Record the evidence of an acceptance, once the prerequisite it allowed was
 * installed: Windows `HKLM\SOFTWARE\DisplayXR\Catalog\AcceptedTerms\<name>`.
 * Who accepted is established here, never taken from the caller: the user of
 * the interactive session the engine runs in (dxr_accepter_pick). @p who gets
 * that user, @p source how it was found: "session", or "flag" (no interactive
 * session: the acceptance came on the command line, and @p who is the account
 * the engine runs as, never a console user), @p session its session id.
 * Returns 1 recorded, 0 recorded in part, -1 not recorded (and always -1
 * where dxr_os_terms_supported() is false).
 */
int
dxr_os_terms_record(
    const struct dxr_terms_evidence *e, char *who, size_t who_cap, const char **source, uint32_t *session);

/*
 * A vendor's own installer (get_vendor_setup.h).
 */

/*!
 * Download, check and start @p s, and look for what it installs with
 * @p present (dxr_vendor_setup_run on the real machine). Windows; elsewhere
 * DXR_GET_NOT_FETCHABLE.
 */
int
dxr_os_vendor_setup(const struct dxr_vendor_setup *s, bool (*present)(void *user), void *user);

/*!
 * Remove the vendor installers that earlier runs could not (still held when the
 * run ended). Quick, says nothing, leaves alone one that is in use or belongs to
 * a run in progress. Not from an elevated process. Windows; elsewhere nothing.
 */
void
dxr_os_vendor_sweep(void);

/*
 * The service, around an installer that replaces something it loads.
 */

//! Stop it. true when it was running, so a failed install can put it back.
bool
dxr_os_stop_service(void);

void
dxr_os_start_service(void);

/*
 * Updating a prerequisite that is present (get_update.h). Windows; elsewhere
 * no catalog asset is such an update, and these do nothing.
 */

/*!
 * Stop the service, then the hosts it starts, and look again until none is
 * left (bounded). In that order because the service starts a host that ended
 * again within seconds. true when the service was running.
 */
bool
dxr_os_quiesce_service(void);

/*!
 * Is a program or library (.exe, .dll) under @p dir (UTF-8) open so that it
 * cannot be replaced? @p which names the first. Nothing is written.
 */
bool
dxr_os_files_in_use(const char *dir, char *which, size_t cap);

//! Remember that the update of @p name to @p build started (DXR_PENDING_UPDATES_KEY); NULL forgets it.
bool
dxr_os_update_mark(const char *name, const char *build);

#ifdef __cplusplus
}
#endif
