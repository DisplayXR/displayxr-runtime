// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get: fetch, verify and install DisplayXR components from the
 *         signed component catalog (#2702 / #2704 / #2705).
 *
 * Standalone on purpose: it links nothing from the runtime, so the browser
 * installer (and any other component installer) can embed the one exe and
 * run it on a box that has no DisplayXR runtime yet.
 *
 * Windows and Linux (ADR-064 step 5). The platform halves sit behind
 * get_os.h; the declarations below that only one platform implements are
 * marked so.
 *
 * Contract: docs/specs/runtime/dxr-get.md.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * A file system path as the platform takes it: UTF-16 on Windows (so a path
 * outside the ANSI code page works), UTF-8 elsewhere. DXR_PF prints one.
 */
#ifdef _WIN32
typedef wchar_t dxr_pchar;
#define DXR_PF "%ls"
#else
typedef char dxr_pchar;
#define DXR_PF "%s"
#endif

enum dxr_get_exit
{
	DXR_GET_OK = 0,
	DXR_GET_USAGE = 2,
	DXR_GET_OFFLINE = 10,       //!< catalog unreachable, unparsable or expired
	DXR_GET_BAD_SIGNATURE = 11, //!< catalog signature (or serial) rejected
	DXR_GET_DOWNLOAD = 20,
	DXR_GET_VERIFY = 21, //!< size / hash / signer (Authenticode, or the detached Ed25519 signature) mismatch
	DXR_GET_CHILD = 30,  //!< a component installer exited non-zero
	DXR_GET_NOT_FETCHABLE = 40,
	DXR_GET_INCOMPATIBLE = 41,     //!< the item's runtime range or class ABI excludes this machine's runtime
	DXR_GET_NOT_INSTALLED = 42,    //!< uninstall: no install receipt for that id
	DXR_GET_CANNOT_UNINSTALL = 43, //!< uninstall: no uninstall command recorded, or other items require it
	//! A prerequisite's licence must be accepted first (`--accept-license <name>=<sha256>`), and was not
	DXR_GET_NEEDS_ACCEPTANCE = 44,
	//! Installed, but the evidence of a licence acceptance (AcceptedTerms) could not be fully recorded
	DXR_GET_TERMS_NOT_RECORDED = 45,
	//! vendor-setup: the vendor's installer ended and its software is not on this machine (cancelled, or it failed)
	DXR_GET_STILL_MISSING = 46,
	//! vendor-setup: the vendor's installer is still open, or another run of it is
	DXR_GET_STILL_RUNNING = 47,
	//! vendor-setup: the software is on this machine, but its installer reported a problem
	DXR_GET_VENDOR_UNSURE = 48,
	//! a prerequisite's update: a program holds its files, nothing was changed
	DXR_GET_IN_USE = 49,
	DXR_GET_NEEDS_ADMIN = 50,
	//! vendor-setup: refused, because this process is elevated and the vendor's installer would inherit it
	DXR_GET_MUST_NOT_ELEVATE = 51,
	//! a prerequisite's update: its installer reported no error, and the new build is not what is recorded
	DXR_GET_NOT_UPDATED = 52,
};

/*
 * Logging: human text to stderr; stdout is reserved for machine output.
 */
void
dxr_log(const char *fmt, ...);

/*
 * HTTP (get_http_win.c: WinHTTP, system/auto proxy; get_http_curl.c: libcurl,
 * the environment's proxy). https only, redirects followed (never to plain
 * http), retries with backoff on 5xx/408/transport errors, none on 4xx.
 */

//! GET into a malloc'd buffer (NUL-terminated for convenience). Returns HTTP-ish status: 200 ok, <0 transport.
int
dxr_http_get_mem(const char *url, char **out, size_t *out_len, size_t max_len);

//! GET into @p path, resuming from @p path's current size with a Range request. @p octet adds
//! `Accept: application/octet-stream` (the GitHub API asset URL needs it). Returns true on a complete file of
//! @p expect_size bytes.
bool
dxr_http_get_file(const char *url, const dxr_pchar *path, uint64_t expect_size, bool octet);

#ifdef _WIN32
//! As @ref dxr_http_get_file, following no redirect at all: the bytes come from the server @p url names, or not.
bool
dxr_http_get_file_direct(const char *url, const dxr_pchar *path, uint64_t expect_size);
#endif
#ifndef _WIN32
//! TEST-ROOT-KEY builds only: also read `file:///<path>` URLs (a fixture's local package and its .sig).
void
dxr_http_allow_file_urls(bool allow);
#endif

/*
 * Verification (get_verify.c, and per platform get_verify_win.c / get_verify_posix.c).
 */

bool
dxr_sha256_file(const dxr_pchar *path, char out_hex[65]);

//! SHA-256 of @p len bytes at @p data, as 64 lowercase hex digits.
bool
dxr_sha256_mem(const void *data, size_t len, char out_hex[65]);

#ifdef _WIN32
//! true when @p path carries a valid Authenticode signature chaining to a trusted root; its leaf
//! signer's simple display name (the CN) goes to @p cn.
bool
dxr_authenticode_signer(const wchar_t *path, char *cn, size_t cn_size);

//! As @ref dxr_authenticode_signer, reading the file through the open handle @p file (a HANDLE).
bool
dxr_authenticode_signer_handle(const wchar_t *path, void *file, char *cn, size_t cn_size);

//! As @ref dxr_authenticode_signer_handle, giving the leaf subject's common name AND organization,
//! each whole. false when either is missing. For a signer who is not one of the catalog's publishers.
bool
dxr_authenticode_names_handle(const wchar_t *path, void *file, char *cn, size_t cn_size, char *org, size_t org_size);
//! SHA-256 of what the open handle @p file (a HANDLE) reads from its start.
bool
dxr_sha256_handle(void *file, char out_hex[65]);
#endif

//! Ed25519 check of @p msg against the compiled-in catalog keys. @p sig_b64 is the .sig file body.
bool
dxr_catalog_signature_ok(const char *msg, size_t msg_len, const char *sig_b64, char key_id_out[9]);

//! NULL in every build that ships. In a TEST ROOT KEY build (CMake DXR_GET_TEST_ROOT_KEY): the banner it
//! prints on every run. Such a build trusts one throwaway key instead of the catalog keys.
const char *
dxr_test_root_key_banner(void);

/*
 * Detection (get_detect_win.c, get_detect_posix.c).
 */

struct dxr_edid_id
{
	uint16_t man;  //!< EDID bytes 8-9 read little-endian (the Leia table's convention: DEL = 44048 = 0xAC10)
	uint16_t prod; //!< EDID bytes 10-11, little-endian
};

//! How many distinct ids of each kind dxr-get gathers as detect evidence (#2742).
#define DXR_MAX_EDIDS 32
#define DXR_MAX_USB 128

//! Fills up to @p max distinct EDID ids of present monitors. Returns the count.
//! Logs once when more distinct ids are present than fit.
int
dxr_detect_edids(struct dxr_edid_id *out, int max);

struct dxr_usb_id
{
	uint16_t vid; //!< USB vendor id
	uint16_t pid; //!< USB product id
};

//! Fills up to @p max distinct VID:PID pairs of present USB devices (SetupAPI, USB enumerator). Returns the count.
//! Logs once when more distinct ids are present than fit.
int
dxr_detect_usb(struct dxr_usb_id *out, int max);

//! true when @p path names an existing file or directory.
bool
dxr_file_exists(const char *path);

#ifdef _WIN32
//! Reads a DWORD (or a decimal REG_SZ) under HKLM, 64-bit view. Returns false when absent.
bool
dxr_reg_read_dword(const char *subkey, const char *value, uint32_t *out);

//! Reads a REG_SZ given as `HKLM\\Sub\\Key\\ValueName` (64-bit view). Returns false when absent.
bool
dxr_reg_read_path_sz(const char *full, char *out, size_t out_size);

//! The same value in the 32-bit registry view. A 32-bit installer (NSIS without SetRegView 64) writes its
//! Add/Remove Programs entry there.
bool
dxr_reg_read_path_sz_32(const char *full, char *out, size_t out_size);

//! true when the `HKLM\\...` key exists (64-bit view).
bool
dxr_reg_key_exists(const char *key);

//! true when a Windows service of that name is installed (running or not).
bool
dxr_service_exists(const char *name);

//! true only when Windows answered that there is no such service; false when it could not be asked.
bool
dxr_service_absent(const char *name);
#endif

#ifdef __cplusplus
}
#endif
