// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get, POSIX: the receipt store and the dpkg database, with the
 *         directory as a parameter so the unit tests run them in a temporary
 *         one (tests/tests_get_posix.cpp). get_os_posix.c passes the fixed
 *         system locations.
 */

#pragma once

#include "get_core.h"

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Where the engine keeps receipts and catalog serials (root-owned, 0755).
#define DXR_POSIX_STATE_DIR "/var/lib/displayxr/catalog"
//! The dpkg status database.
#define DXR_POSIX_DPKG_STATUS "/var/lib/dpkg/status"

//! A receipt id that is safe as a file name: no separator, no leading dot, below 96 bytes.
bool
dxr_posix_receipt_id_ok(const char *id);

//! `<dir>/<id>.json`. false when there is none or it does not parse.
bool
dxr_posix_receipt_read(const char *dir, const char *id, struct dxr_receipt *r);

/*!
 * Write `<dir>/<id>.json` (0644) through a temporary file and a rename, so a
 * reader never sees half a receipt. The directory must exist.
 */
bool
dxr_posix_receipt_write(const char *dir, const struct dxr_receipt *r);

bool
dxr_posix_receipt_delete(const char *dir, const char *id);

//! Every `<dir>/*.json` that reads as a receipt, up to @p max.
int
dxr_posix_receipts_all(const char *dir, struct dxr_receipt *out, int max);

//! `<dir>/<name>.serial`: the highest catalog serial accepted under that name.
bool
dxr_posix_serial_read(const char *dir, const char *name, long long *out);

bool
dxr_posix_serial_write(const char *dir, const char *name, long long v);

//! The installed version of @p package, from the dpkg status file at @p status_path.
bool
dxr_posix_pkg_version(const char *status_path, const char *package, char *out, size_t out_size);

/*!
 * Open @p path for writing without following a symbolic link at it.
 * @p append: the file must already exist and is appended to (a resumed
 * download). Otherwise whatever is at @p path is removed and a new file is
 * created exclusively (0644). NULL on failure.
 */
FILE *
dxr_posix_open_write(const char *path, bool append);

/*!
 * A directory only root can change: not a symbolic link, owned by root, not
 * writable by group or others. What root may write a file into and then trust.
 */
bool
dxr_posix_dir_root_only(const char *path);

/*!
 * The `Package:` field of the .deb at @p path, read by @p dpkg_deb
 * (`dpkg-deb -f <path> Package`, a fixed argv, no shell, waited at most 60 s).
 * false when it cannot be read.
 */
bool
dxr_posix_deb_package(const char *dpkg_deb, const char *path, char *out, size_t out_size);

#ifdef __cplusplus
}
#endif
