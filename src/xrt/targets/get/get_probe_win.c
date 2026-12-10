// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get, Windows: running a `probe` detect rule's program
 *         (get_os.h; dxr-get.md § Detection).
 *
 * The probe is a vendor-signed program dxr-get downloads and starts, and
 * dxr-get may be elevated (the bundle runs it so). So:
 * - the bytes it starts are the bytes it checked: the file is opened without
 *   write or delete sharing, hashed and Authenticode-checked through that
 *   handle, and started while the handle is held;
 * - elevated, it starts a copy in a new directory whose DACL lets only
 *   SYSTEM and Administrators write, so nothing the calling user can write
 *   (the download cache is under %ProgramData%) sits beside it to be loaded;
 * - hidden (no window), stdin and stderr on NUL, stdout through a pipe read
 *   to at most a bound, in a job object that is killed on timeout.
 */

#include "get.h"
#include "get_core.h"
#include "get_os.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <sddl.h>
#include <shlobj.h>

#include <stdio.h>
#include <string.h>

#ifndef IMAGE_FILE_MACHINE_ARM64
#define IMAGE_FILE_MACHINE_ARM64 0xAA64
#endif

//! SYSTEM and Administrators: full control; Users: read and execute. Not inherited from above.
#define PROBE_DIR_SDDL L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x1200a9;;;BU)"

static const char *
jstr(const cJSON *o, const char *k)
{
	const cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
	return cJSON_IsString(v) ? v->valuestring : NULL;
}

static void
say(char *reason, size_t reason_size, const char *what, DWORD err)
{
	(void)snprintf(reason, reason_size, "%s (error %lu)", what, (unsigned long)err);
}

typedef BOOL(WINAPI *is_wow64_process2_fn)(HANDLE, USHORT *, USHORT *);

bool
dxr_os_native_arm64(void)
{
	// IsWow64Process2 (Windows 10 1709+) names the machine whatever this
	// process is: an x64 dxr-get runs emulated on ARM64.
	HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
	FARPROC p = k32 ? GetProcAddress(k32, "IsWow64Process2") : NULL;
	is_wow64_process2_fn fn = NULL;
	if (p != NULL) {
		memcpy(&fn, &p, sizeof(fn));
	}
	USHORT process = 0, native = 0;
	return fn != NULL && fn(GetCurrentProcess(), &process, &native) && native == IMAGE_FILE_MACHINE_ARM64;
}

int
dxr_os_probe_verify(const struct dxr_catalog *c,
                    const cJSON *item,
                    const cJSON *asset,
                    const wchar_t *path,
                    bool allow_unsigned,
                    char *reason,
                    size_t reason_size)
{
	// The Authenticode signer is checked in dxr_os_probe_run, on the handle
	// the probe is started through.
	(void)c;
	(void)item;
	(void)asset;
	(void)path;
	(void)allow_unsigned;
	reason[0] = '\0';
	return DXR_GET_OK;
}

//! Opened for reading only, sharing reading only: nobody can write, rename or delete it while held.
static HANDLE
open_locked(const wchar_t *path)
{
	return CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
}

/*!
 * Elevated: copy @p src (held) into a new administrators-only directory.
 * @p dir and @p copy get the paths, for the caller to remove.
 */
static bool
private_copy(HANDLE src, const char *file, wchar_t *dir, wchar_t *copy, size_t cap, char *reason, size_t reason_size)
{
	wchar_t *pd = NULL;
	if (FAILED(SHGetKnownFolderPath(&FOLDERID_ProgramData, 0, NULL, &pd))) {
		say(reason, reason_size, "no ProgramData folder", GetLastError());
		return false;
	}
	wchar_t base[MAX_PATH];
	(void)_snwprintf(base, MAX_PATH, L"%ls\\DisplayXR", pd);
	CoTaskMemFree(pd);
	(void)SHCreateDirectoryExW(NULL, base, NULL);
	SECURITY_ATTRIBUTES sa;
	memset(&sa, 0, sizeof(sa));
	sa.nLength = sizeof(sa);
	if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(PROBE_DIR_SDDL, SDDL_REVISION_1,
	                                                          &sa.lpSecurityDescriptor, NULL)) {
		say(reason, reason_size, "cannot build the probe directory's ACL", GetLastError());
		return false;
	}
	bool made = false;
	for (int attempt = 0; attempt < 8 && !made; attempt++) {
		// A name nobody could have made in advance: CreateDirectoryW fails on
		// an existing one, so the directory is always ours, with our ACL.
		(void)_snwprintf(dir, cap, L"%ls\\probe-%lu-%llu-%d", base, (unsigned long)GetCurrentProcessId(),
		                 (unsigned long long)GetTickCount64(), attempt);
		made = CreateDirectoryW(dir, &sa) != FALSE;
	}
	LocalFree(sa.lpSecurityDescriptor);
	if (!made) {
		say(reason, reason_size, "cannot create the probe directory", GetLastError());
		return false;
	}
	wchar_t wfile[MAX_PATH];
	(void)MultiByteToWideChar(CP_UTF8, 0, file, -1, wfile, MAX_PATH);
	(void)_snwprintf(copy, cap, L"%ls\\%ls", dir, wfile);
	HANDLE dst = CreateFileW(copy, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
	if (dst == INVALID_HANDLE_VALUE) {
		say(reason, reason_size, "cannot create the probe copy", GetLastError());
		RemoveDirectoryW(dir);
		return false;
	}
	LARGE_INTEGER zero;
	zero.QuadPart = 0;
	bool ok = SetFilePointerEx(src, zero, NULL, FILE_BEGIN) != FALSE;
	static char buf[64 * 1024];
	while (ok) {
		DWORD got = 0, put = 0;
		if (!ReadFile(src, buf, sizeof(buf), &got, NULL)) {
			ok = false;
			break;
		}
		if (got == 0) {
			break;
		}
		ok = WriteFile(dst, buf, got, &put, NULL) && put == got;
	}
	CloseHandle(dst);
	if (!ok) {
		say(reason, reason_size, "cannot copy the probe", GetLastError());
		DeleteFileW(copy);
		RemoveDirectoryW(dir);
	}
	return ok;
}

int
dxr_os_probe_run(const wchar_t *path,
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
                 size_t reason_size)
{
	*out_len = 0;
	*truncated = false;
	*timed_out = false;
	*exit_code = -1;
	reason[0] = '\0';
	const char *sha = jstr(asset, "sha256");
	const char *file = jstr(asset, "file");
	if (sha == NULL || file == NULL) {
		(void)snprintf(reason, reason_size, "malformed probe entry");
		return DXR_GET_VERIFY;
	}

	HANDLE src = open_locked(path);
	if (src == INVALID_HANDLE_VALUE) {
		say(reason, reason_size, "cannot open the downloaded probe", GetLastError());
		return DXR_GET_CHILD;
	}
	wchar_t dir[MAX_PATH] = {0}, copy[MAX_PATH] = {0};
	const wchar_t *run_path = path;
	HANDLE lock = src;
	if (dxr_os_is_admin()) {
		if (!private_copy(src, file, dir, copy, MAX_PATH, reason, reason_size)) {
			CloseHandle(src);
			return DXR_GET_CHILD;
		}
		CloseHandle(src);
		lock = open_locked(copy);
		if (lock == INVALID_HANDLE_VALUE) {
			say(reason, reason_size, "cannot open the probe copy", GetLastError());
			DeleteFileW(copy);
			RemoveDirectoryW(dir);
			return DXR_GET_CHILD;
		}
		run_path = copy;
	}

	int result = DXR_GET_CHILD;
	HANDLE rd = NULL, wr = NULL, nul = INVALID_HANDLE_VALUE, job = NULL;
	LPPROC_THREAD_ATTRIBUTE_LIST attrs = NULL;
	PROCESS_INFORMATION pi;
	memset(&pi, 0, sizeof(pi));

	// The bytes about to start: their hash, and who signed them.
	char got[65] = {0};
	if (!dxr_sha256_handle(lock, got) || _stricmp(got, sha) != 0) {
		(void)snprintf(reason, reason_size, "SHA-256 of the probe does not match the catalog");
		result = DXR_GET_VERIFY;
		goto done;
	}
	if (allow_unsigned) { // a test-root-key build only (dxr_dev_switches_resolve)
		dxr_log("probe: WARNING Authenticode check skipped (DXR_GET_ALLOW_UNSIGNED, test-root-key build)\n");
	} else {
		char cn[256];
		if (!dxr_authenticode_signer_handle(run_path, lock, cn, sizeof(cn))) {
			(void)snprintf(reason, reason_size, "the probe has no valid Authenticode signature");
			result = DXR_GET_VERIFY;
			goto done;
		}
		if (signer == NULL || strcmp(cn, signer) != 0) {
			(void)snprintf(reason, reason_size, "the probe is signed by \"%s\", not \"%s\"", cn,
			               signer ? signer : "(none)");
			result = DXR_GET_VERIFY;
			goto done;
		}
	}

	SECURITY_ATTRIBUTES inherit;
	memset(&inherit, 0, sizeof(inherit));
	inherit.nLength = sizeof(inherit);
	inherit.bInheritHandle = TRUE;
	if (!CreatePipe(&rd, &wr, &inherit, 0) || !SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0)) {
		say(reason, reason_size, "cannot create a pipe", GetLastError());
		goto done;
	}
	nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
	                  OPEN_EXISTING, 0, NULL);
	if (nul == INVALID_HANDLE_VALUE) {
		say(reason, reason_size, "cannot open NUL", GetLastError());
		goto done;
	}
	// The child inherits exactly these two handles, nothing else dxr-get holds.
	HANDLE inherited[2] = {wr, nul};
	SIZE_T attr_size = 0;
	(void)InitializeProcThreadAttributeList(NULL, 1, 0, &attr_size);
	attrs = (LPPROC_THREAD_ATTRIBUTE_LIST)HeapAlloc(GetProcessHeap(), 0, attr_size);
	if (attrs == NULL || !InitializeProcThreadAttributeList(attrs, 1, 0, &attr_size) ||
	    !UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, sizeof(inherited), NULL,
	                               NULL)) {
		say(reason, reason_size, "cannot set up the probe's handles", GetLastError());
		if (attrs != NULL) {
			HeapFree(GetProcessHeap(), 0, attrs);
			attrs = NULL;
		}
		goto done;
	}
	job = CreateJobObjectW(NULL, NULL);
	JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim;
	memset(&lim, 0, sizeof(lim));
	lim.BasicLimitInformation.LimitFlags =
	    JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
	if (job == NULL || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof(lim))) {
		say(reason, reason_size, "cannot create a job object", GetLastError());
		goto done;
	}

	STARTUPINFOEXW si;
	memset(&si, 0, sizeof(si));
	si.StartupInfo.cb = sizeof(si);
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
	si.StartupInfo.wShowWindow = SW_HIDE;
	si.StartupInfo.hStdInput = nul;
	si.StartupInfo.hStdOutput = wr;
	si.StartupInfo.hStdError = nul;
	si.lpAttributeList = attrs;
	wchar_t cmd[MAX_PATH + 4];
	(void)_snwprintf(cmd, MAX_PATH + 4, L"\"%ls\"", run_path);
	wchar_t cwd[MAX_PATH];
	if (GetSystemDirectoryW(cwd, MAX_PATH) == 0) {
		cwd[0] = 0;
	}
	if (!CreateProcessW(run_path, cmd, NULL, NULL, TRUE,
	                    CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, NULL,
	                    cwd[0] ? cwd : NULL, &si.StartupInfo, &pi)) {
		say(reason, reason_size, "cannot start the probe", GetLastError());
		goto done;
	}
	if (!AssignProcessToJobObject(job, pi.hProcess)) {
		say(reason, reason_size, "cannot put the probe in a job", GetLastError());
		TerminateProcess(pi.hProcess, 1);
		goto done;
	}
	ResumeThread(pi.hThread);
	CloseHandle(wr); // the child holds the only write end now: EOF when it exits
	wr = NULL;

	const ULONGLONG start = GetTickCount64();
	for (;;) {
		const bool alive = WaitForSingleObject(pi.hProcess, 0) == WAIT_TIMEOUT;
		DWORD avail = 0;
		while (!*truncated && PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail > 0) {
			char chunk[4096];
			DWORD n = 0;
			if (!ReadFile(rd, chunk, avail < sizeof(chunk) ? avail : (DWORD)sizeof(chunk), &n, NULL) ||
			    n == 0) {
				break;
			}
			if (*out_len + n > max_out) {
				*truncated = true;
				break;
			}
			memcpy(out + *out_len, chunk, n);
			*out_len += n;
		}
		if (*truncated) {
			TerminateJobObject(job, 1);
			break;
		}
		if (!alive) {
			break;
		}
		if (GetTickCount64() - start >= timeout_ms) {
			*timed_out = true;
			TerminateJobObject(job, 1);
			break;
		}
		Sleep(20);
	}
	(void)WaitForSingleObject(pi.hProcess, 5000);
	DWORD code = (DWORD)-1;
	if (!*timed_out && !*truncated && GetExitCodeProcess(pi.hProcess, &code) && code != STILL_ACTIVE) {
		*exit_code = (int)code;
	}
	out[*out_len] = '\0';
	result = DXR_GET_OK;

done:
	if (pi.hProcess != NULL) {
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	}
	if (job != NULL) {
		CloseHandle(job); // kills whatever the probe left running
	}
	if (attrs != NULL) {
		DeleteProcThreadAttributeList(attrs);
		HeapFree(GetProcessHeap(), 0, attrs);
	}
	if (nul != INVALID_HANDLE_VALUE) {
		CloseHandle(nul);
	}
	if (wr != NULL) {
		CloseHandle(wr);
	}
	if (rd != NULL) {
		CloseHandle(rd);
	}
	CloseHandle(lock);
	if (copy[0] != 0) {
		DeleteFileW(copy);
		RemoveDirectoryW(dir);
	}
	return result;
}
