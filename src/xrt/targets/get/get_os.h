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
 * The service, around an installer that replaces something it loads.
 */

//! Stop it. true when it was running, so a failed install can put it back.
bool
dxr_os_stop_service(void);

void
dxr_os_start_service(void);

#ifdef __cplusplus
}
#endif
