// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get, Windows: the kept copy of an accepted licence text, and
 *         who accepted it. See get_terms_store.h.
 */

#include "get_terms_store.h"

#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <shlobj.h>
#include <wtsapi32.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Folders: protected (nothing inherited from ProgramData, where Users may
 * create folders), owner Administrators, SYSTEM and Administrators full
 * control, Users read. OICI: the files in them get the same.
 */
#define DIR_SDDL L"O:BAD:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FR;;;BU)"
#define FILE_SDDL L"O:BAD:PAI(A;;FA;;;SY)(A;;FA;;;BA)(A;;FR;;;BU)"

static void
say(char *why, size_t cap, const char *what, unsigned long err)
{
	if (why != NULL && cap > 0) {
		if (err != 0) {
			(void)snprintf(why, cap, "%s (error %lu)", what, err);
		} else {
			(void)snprintf(why, cap, "%s", what);
		}
	}
}

//! SHA-256 of the file at @p path, 64 lowercase hex digits. Read share only: nobody writes it meanwhile.
static bool
sha256_of(const wchar_t *path, char out[65])
{
	bool ok = false;
	BCRYPT_ALG_HANDLE alg = NULL;
	BCRYPT_HASH_HANDLE h = NULL;
	uint8_t d[32], buf[65536];
	out[0] = '\0';
	HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
	                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
	if (f == INVALID_HANDLE_VALUE) {
		return false;
	}
	if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0 ||
	    BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) != 0) {
		goto out;
	}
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
	if (BCryptFinishHash(h, d, 32, 0) != 0) {
		goto out;
	}
	for (int i = 0; i < 32; i++) {
		(void)snprintf(out + 2 * i, 3, "%02x", d[i]);
	}
	ok = true;
out:
	if (h) {
		BCryptDestroyHash(h);
	}
	if (alg) {
		BCryptCloseAlgorithmProvider(alg, 0);
	}
	CloseHandle(f);
	return ok;
}

//! SHA-256 of @p len bytes at @p data, 64 lowercase hex digits.
static bool
sha256_mem(const void *data, size_t len, char out[65])
{
	bool ok = false;
	BCRYPT_ALG_HANDLE alg = NULL;
	BCRYPT_HASH_HANDLE h = NULL;
	uint8_t d[32];
	out[0] = '\0';
	if (len > 0xFFFFFFFFu || BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0 ||
	    BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) != 0) {
		goto out;
	}
	if ((len > 0 && BCryptHashData(h, (PUCHAR)data, (ULONG)len, 0) != 0) || BCryptFinishHash(h, d, 32, 0) != 0) {
		goto out;
	}
	for (int i = 0; i < 32; i++) {
		(void)snprintf(out + 2 * i, 3, "%02x", d[i]);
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

//! An existing folder that is not a reparse point.
static bool
plain_dir(const wchar_t *path)
{
	const DWORD a = GetFileAttributesW(path);
	return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0 &&
	       (a & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}

/*!
 * Make @p path a folder (when it is not one), and when @p lock give it the
 * protected DACL and owner of DIR_SDDL. Refuses a reparse point.
 */
static bool
make_dir(wchar_t *path, bool lock, char *why, size_t why_cap)
{
	PSECURITY_DESCRIPTOR sd = NULL;
	if (lock && !ConvertStringSecurityDescriptorToSecurityDescriptorW(DIR_SDDL, SDDL_REVISION_1, &sd, NULL)) {
		say(why, why_cap, "the folder's security descriptor could not be made", GetLastError());
		return false;
	}
	SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
	if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES && !CreateDirectoryW(path, lock ? &sa : NULL) &&
	    GetLastError() != ERROR_ALREADY_EXISTS) {
		say(why, why_cap, "a folder for the kept licence texts could not be created", GetLastError());
		LocalFree(sd);
		return false;
	}
	if (!plain_dir(path)) {
		say(why, why_cap, "a folder on the way to the kept licence texts is not a plain folder (a link?)", 0);
		LocalFree(sd);
		return false;
	}
	bool ok = true;
	if (lock) {
		// Also over a folder someone else created first: its owner and DACL are replaced.
		BOOL present = FALSE, defaulted = FALSE;
		PACL dacl = NULL;
		PSID owner = NULL;
		DWORD e = ERROR_INVALID_DATA;
		if (GetSecurityDescriptorDacl(sd, &present, &dacl, &defaulted) &&
		    GetSecurityDescriptorOwner(sd, &owner, &defaulted)) {
			e = SetNamedSecurityInfoW(path, SE_FILE_OBJECT,
			                          OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION |
			                              PROTECTED_DACL_SECURITY_INFORMATION,
			                          owner, NULL, dacl, NULL);
		}
		if (e != ERROR_SUCCESS) {
			say(why, why_cap, "the folder of the kept licence texts could not be locked to administrators",
			    e);
			ok = false;
		}
	}
	LocalFree(sd);
	return ok;
}

bool
dxr_terms_keep_copy(const wchar_t *root,
                    const char *sha256,
                    const void *text,
                    size_t len,
                    wchar_t *path_out,
                    size_t path_cap,
                    char *why,
                    size_t why_cap)
{
	char name[80], got[65];
	if (path_cap > 0) {
		path_out[0] = L'\0';
	}
	if (!dxr_terms_copy_name(sha256, name, sizeof(name)) || (text == NULL && len > 0) || len > 0xFFFFFFFFu) {
		say(why, why_cap, "not a licence text and its SHA-256", 0);
		return false;
	}
	// The text given must be the one accepted, before anything is looked at on disk.
	if (!sha256_mem(text, len, got) || strncmp(got, name, 64) != 0) {
		say(why, why_cap, "the licence text given does not hash to what was accepted", 0);
		return false;
	}
	wchar_t base[MAX_PATH], dir[MAX_PATH], final_path[MAX_PATH], tmp[MAX_PATH];
	if (root != NULL) {
		(void)_snwprintf(base, MAX_PATH, L"%ls", root);
	} else {
		wchar_t *pd = NULL;
		if (FAILED(SHGetKnownFolderPath(&FOLDERID_ProgramData, 0, NULL, &pd))) {
			say(why, why_cap, "ProgramData could not be found", 0);
			return false;
		}
		(void)_snwprintf(base, MAX_PATH, L"%ls", pd);
		CoTaskMemFree(pd);
	}
	base[MAX_PATH - 1] = L'\0';
	if (!plain_dir(base)) {
		say(why, why_cap, "the folder the kept licence texts go under is missing, or a link", 0);
		return false;
	}
	// <root>\DisplayXR (shared with the download cache: left as it is), then the two locked folders.
	(void)_snwprintf(dir, MAX_PATH, L"%ls\\DisplayXR", base);
	if (!make_dir(dir, false, why, why_cap)) {
		return false;
	}
	(void)_snwprintf(dir, MAX_PATH, L"%ls\\DisplayXR\\Catalog", base);
	if (!make_dir(dir, true, why, why_cap)) {
		return false;
	}
	(void)_snwprintf(dir, MAX_PATH, L"%ls\\DisplayXR\\Catalog\\AcceptedTerms", base);
	if (!make_dir(dir, true, why, why_cap)) {
		return false;
	}
	const int n = _snwprintf(final_path, MAX_PATH, L"%ls\\%hs", dir, name);
	if (n < 0 || n >= MAX_PATH) {
		say(why, why_cap, "the path of the kept licence text is too long", 0);
		return false;
	}
	// Content-addressed: a copy already there that hashes right is the same text.
	const DWORD fa = GetFileAttributesW(final_path);
	if (fa != INVALID_FILE_ATTRIBUTES && (fa & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) == 0 &&
	    sha256_of(final_path, got) && strncmp(got, name, 64) == 0) {
		(void)_snwprintf(path_out, path_cap, L"%ls", final_path);
		return true;
	}
	(void)_snwprintf(tmp, MAX_PATH, L"%ls.%lu.tmp", final_path, (unsigned long)GetCurrentProcessId());

	PSECURITY_DESCRIPTOR sd = NULL;
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(FILE_SDDL, SDDL_REVISION_1, &sd, NULL)) {
		say(why, why_cap, "the file's security descriptor could not be made", GetLastError());
		return false;
	}
	SECURITY_ATTRIBUTES sa = {sizeof(sa), sd, FALSE};
	HANDLE f = CreateFileW(tmp, GENERIC_WRITE, 0, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	LocalFree(sd);
	if (f == INVALID_HANDLE_VALUE) {
		say(why, why_cap, "the kept licence text could not be written", GetLastError());
		return false;
	}
	DWORD put = 0;
	const BOOL wrote = len == 0 || (WriteFile(f, text, (DWORD)len, &put, NULL) && put == (DWORD)len);
	const BOOL flushed = FlushFileBuffers(f);
	CloseHandle(f);
	if (!wrote || !flushed) {
		say(why, why_cap, "the kept licence text could not be written in full", GetLastError());
		(void)DeleteFileW(tmp);
		return false;
	}
	if (!sha256_of(tmp, got) || strncmp(got, name, 64) != 0) {
		say(why, why_cap, "the kept licence text does not hash to what was accepted once written", 0);
		(void)DeleteFileW(tmp);
		return false;
	}
	if (!MoveFileExW(tmp, final_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
		say(why, why_cap, "the kept licence text could not be moved into place", GetLastError());
		(void)DeleteFileW(tmp);
		return false;
	}
	if (!sha256_of(final_path, got) || strncmp(got, name, 64) != 0) {
		say(why, why_cap, "the kept licence text in place does not hash to what was accepted", 0);
		return false;
	}
	(void)_snwprintf(path_out, path_cap, L"%ls", final_path);
	return true;
}

//! UTF-16 -> UTF-8 into @p out; false (and empty) when it does not fit.
static bool
to_utf8(const wchar_t *w, char *out, size_t cap)
{
	if (cap == 0) {
		return false;
	}
	out[0] = '\0';
	const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL);
	if (n <= 0) {
		out[0] = '\0';
		return false;
	}
	return true;
}

static void
session_user(DWORD session, struct dxr_session_user *u)
{
	memset(u, 0, sizeof(*u));
	u->session = session;
	if (session == 0xFFFFFFFFu) {
		return;
	}
	LPWSTR user = NULL, dom = NULL;
	DWORD n = 0;
	if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSUserName, &user, &n) && user != NULL) {
		char u8[148] = {0}, d8[148] = {0}; // both fit in dxr_session_user::user
		if (user[0] != L'\0' && to_utf8(user, u8, sizeof(u8))) {
			if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSDomainName, &dom, &n) &&
			    dom != NULL) {
				(void)to_utf8(dom, d8, sizeof(d8));
			}
			(void)snprintf(u->user, sizeof(u->user), "%s%s%s", d8, d8[0] ? "\\" : "", u8);
		}
		u->known = true; // read; an empty user means nobody is signed in to it
	}
	if (user != NULL) {
		WTSFreeMemory(user);
	}
	if (dom != NULL) {
		WTSFreeMemory(dom);
	}
}

void
dxr_session_users(struct dxr_session_user *own, struct dxr_session_user *console)
{
	DWORD s = 0;
	if (ProcessIdToSessionId(GetCurrentProcessId(), &s)) {
		session_user(s, own);
	} else {
		memset(own, 0, sizeof(*own));
	}
	session_user(WTSGetActiveConsoleSessionId(), console);
}

bool
dxr_process_user(char *out, size_t cap)
{
	if (cap == 0) {
		return false;
	}
	out[0] = '\0';
	HANDLE tok = NULL;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
		return false;
	}
	union {
		TOKEN_USER tu;
		uint8_t raw[512];
	} buf;
	DWORD got = 0;
	const BOOL ok = GetTokenInformation(tok, TokenUser, &buf, sizeof(buf), &got);
	CloseHandle(tok);
	if (!ok) {
		return false;
	}
	wchar_t name[256], dom[256];
	DWORD nn = 256, dn = 256;
	SID_NAME_USE use;
	if (!LookupAccountSidW(NULL, buf.tu.User.Sid, name, &nn, dom, &dn, &use)) {
		return false;
	}
	char n8[256], d8[256];
	if (!to_utf8(name, n8, sizeof(n8)) || !to_utf8(dom, d8, sizeof(d8))) {
		return false;
	}
	(void)snprintf(out, cap, "%s%s%s", d8, d8[0] ? "\\" : "", n8);
	return true;
}
