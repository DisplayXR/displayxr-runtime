// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get verification, Windows half: SHA-256 (CNG) and the
 *         Authenticode signer (WinVerifyTrust). The catalog signature is
 *         get_verify.c's, on every platform.
 */

#include "get.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>

#include <stdio.h>
#include <string.h>

bool
dxr_sha256_file(const wchar_t *path, char out_hex[65])
{
	HANDLE f =
	    CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
	if (f == INVALID_HANDLE_VALUE) {
		return false;
	}
	const bool ok = dxr_sha256_handle(f, out_hex);
	CloseHandle(f);
	return ok;
}

bool
dxr_sha256_handle(void *file, char out_hex[65])
{
	bool ok = false;
	BCRYPT_ALG_HANDLE alg = NULL;
	BCRYPT_HASH_HANDLE h = NULL;
	HANDLE f = (HANDLE)file;
	LARGE_INTEGER zero;
	zero.QuadPart = 0;
	if (!SetFilePointerEx(f, zero, NULL, FILE_BEGIN)) {
		return false;
	}
	if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0 ||
	    BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) != 0) {
		goto out;
	}
	static uint8_t buf[1 << 20];
	for (;;) {
		DWORD got = 0;
		if (!ReadFile(f, buf, sizeof(buf), &got, NULL)) {
			goto out;
		}
		if (got == 0) {
			break;
		}
		if (BCryptHashData(h, buf, got, 0) != 0) {
			goto out;
		}
	}
	uint8_t d[32];
	if (BCryptFinishHash(h, d, 32, 0) != 0) {
		goto out;
	}
	for (int i = 0; i < 32; i++) {
		(void)snprintf(out_hex + 2 * i, 3, "%02x", d[i]);
	}
	ok = true;
out:
	if (h) {
		BCryptDestroyHash(h);
	}
	if (alg) {
		BCryptCloseAlgorithmProvider(alg, 0);
	}
	return ok;
}

bool
dxr_authenticode_signer(const wchar_t *path, char *cn, size_t cn_size)
{
	return dxr_authenticode_signer_handle(path, NULL, cn, cn_size);
}

//! One attribute of the subject of @p cert, as UTF-8. false when it is absent or does not fit whole.
static bool
subject_attr(const CERT_CONTEXT *cert, const char *oid, char *out, size_t out_size)
{
	wchar_t w[256];
	out[0] = '\0';
	const DWORD n = CertGetNameStringW(cert, CERT_NAME_ATTR_TYPE, 0, (void *)oid, w, 256);
	// 1 = only the terminator: no such attribute. 256 = it may have been cut.
	if (n <= 1 || n >= 256 || WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)out_size, NULL, NULL) <= 0) {
		out[0] = '\0';
		return false;
	}
	return true;
}

/*!
 * The one Authenticode check. @p org NULL: @p cn gets the leaf's simple
 * display name. Otherwise both get the subject's own attributes, and one that
 * is missing fails. @p prov_flags: WINTRUST_DATA::dwProvFlags.
 */
static bool
authenticode(const wchar_t *path, void *file, DWORD prov_flags, char *cn, size_t cn_size, char *org, size_t org_size)
{
	cn[0] = '\0';
	if (org != NULL) {
		org[0] = '\0';
	}
	WINTRUST_FILE_INFO fi;
	memset(&fi, 0, sizeof(fi));
	fi.cbStruct = sizeof(fi);
	fi.pcwszFilePath = path;
	// With a handle, WinVerifyTrust reads the bytes through it: the ones a
	// caller holding it open without write sharing is about to start.
	fi.hFile = (HANDLE)file;
	WINTRUST_DATA wd;
	memset(&wd, 0, sizeof(wd));
	wd.cbStruct = sizeof(wd);
	wd.dwUIChoice = WTD_UI_NONE;
	wd.fdwRevocationChecks = WTD_REVOKE_NONE;
	wd.dwUnionChoice = WTD_CHOICE_FILE;
	wd.pFile = &fi;
	wd.dwStateAction = WTD_STATEACTION_VERIFY;
	// Revocation over the network would turn a captive portal into a hard
	// failure; the payload hash pinned by the signed catalog already binds
	// the exact bytes, so the chain check here is about WHO signed them.
	wd.dwProvFlags = prov_flags;
	GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
	LONG st = WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &wd);
	bool ok = false;
	if (st == ERROR_SUCCESS) {
		CRYPT_PROVIDER_DATA *pd = WTHelperProvDataFromStateData(wd.hWVTStateData);
		CRYPT_PROVIDER_SGNR *sg = pd ? WTHelperGetProvSignerFromChain(pd, 0, FALSE, 0) : NULL;
		CRYPT_PROVIDER_CERT *pc = sg ? WTHelperGetProvCertFromChain(sg, 0) : NULL;
		if (pc != NULL && pc->pCert != NULL && org != NULL) {
			ok = subject_attr(pc->pCert, szOID_COMMON_NAME, cn, cn_size) &&
			     subject_attr(pc->pCert, szOID_ORGANIZATION_NAME, org, org_size);
		} else if (pc != NULL && pc->pCert != NULL) {
			wchar_t w[256];
			if (CertGetNameStringW(pc->pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, NULL, w, 256) > 1) {
				(void)WideCharToMultiByte(CP_UTF8, 0, w, -1, cn, (int)cn_size, NULL, NULL);
				ok = true;
			}
		}
	} else {
		dxr_log("  Authenticode: not validly signed (0x%08lx)\n", (unsigned long)st);
	}
	wd.dwStateAction = WTD_STATEACTION_CLOSE;
	(void)WinVerifyTrust((HWND)INVALID_HANDLE_VALUE, &action, &wd);
	return ok;
}

bool
dxr_authenticode_signer_handle(const wchar_t *path, void *file, char *cn, size_t cn_size)
{
	return authenticode(path, file, WTD_CACHE_ONLY_URL_RETRIEVAL, cn, cn_size, NULL, 0);
}

bool
dxr_authenticode_names_handle(const wchar_t *path, void *file, char *cn, size_t cn_size, char *org, size_t org_size)
{
	// Windows fetches a root certificate it trusts but does not have yet the
	// first time it is needed, so this may use the network (the file was just
	// downloaded). Anything short of a trusted chain still fails.
	return authenticode(path, file, 0, cn, cn_size, org, org_size);
}
