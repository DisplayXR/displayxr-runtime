// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get, Windows: downloading, holding and starting a vendor's own
 *         installer (get_vendor_setup.h).
 *
 * It runs as the signed-in user, not elevated, and everything it writes is
 * that user's: `%LOCALAPPDATA%\DisplayXR\VendorSetup`. Never the machine's
 * download cache, which the elevated engine reads.
 *
 * - The bytes started are the bytes checked: the file is opened without write
 *   or delete sharing, its size, hash and signature are read through that
 *   handle, and it is started while the handle is held.
 * - It is started from a new directory of its own, so no file of an earlier
 *   download sits beside it to be loaded.
 * - It is started through the shell with the default verb and no arguments:
 *   its own manifest and its own code decide when Windows asks for
 *   permission, and the prompt names the vendor. dxr-get passes no elevation
 *   on, because it refuses to run this verb elevated at all.
 */

#include "get.h"
#include "get_os.h"
#include "get_vendor_setup.h"
#include "get_vendor_setup_win.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>

#include <stdio.h>
#include <string.h>

//! How long the vendor's installer may stay open. It has a person in front of it.
#define VENDOR_WAIT_MS (4u * 60u * 60u * 1000u)

static struct
{
	HANDLE mutex;
	HANDLE file;
	wchar_t base[MAX_PATH]; //!< %LOCALAPPDATA%\DisplayXR\VendorSetup
	wchar_t part[MAX_PATH]; //!< <base>\<sha256>.part
	wchar_t dir[MAX_PATH];  //!< <base>\run-<random>, "" when not made
	wchar_t exe[MAX_PATH];  //!< <dir>\<file>, "" when not there
	bool running;           //!< the installer was left running
	struct dxr_vendor_hooks hooks;
} g;

static bool
path_join(wchar_t *out, const wchar_t *dir, const wchar_t *tail)
{
	const int n = _snwprintf(out, MAX_PATH, L"%ls\\%ls", dir, tail);
	if (n <= 0 || n >= MAX_PATH) {
		out[0] = L'\0';
		return false;
	}
	return true;
}

/*
 * A virus scanner, or Windows itself just after a program ended, can hold a
 * file for a moment. So each of these tries again, every 100 ms.
 */
#define VENDOR_TRIES 100

static bool
gone(void)
{
	const DWORD e = GetLastError();
	return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
}

static bool
move_file(const wchar_t *from, const wchar_t *to)
{
	for (int i = 0; i < VENDOR_TRIES; i++) {
		if (MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING)) {
			return true;
		}
		if (gone()) {
			return false;
		}
		Sleep(100);
	}
	return false;
}

static void
remove_file(const wchar_t *path, int tries)
{
	for (int i = 0; i < tries && !DeleteFileW(path) && !gone(); i++) {
		Sleep(100);
	}
}

static void
remove_dir(const wchar_t *path, int tries)
{
	for (int i = 0; i < tries && !RemoveDirectoryW(path) && !gone(); i++) {
		Sleep(100);
	}
}

static bool
op_is_elevated(void *user)
{
	(void)user;
	return dxr_os_is_admin();
}

static bool
op_present(void *user)
{
	(void)user;
	return g.hooks.present != NULL && g.hooks.present(g.hooks.user);
}

//! Remove what a run that was killed left behind. One still in use stays: its file is held.
static void
sweep_old_runs(int tries)
{
	wchar_t pattern[MAX_PATH];
	if (!path_join(pattern, g.base, L"run-*")) {
		return;
	}
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pattern, &fd);
	if (h == INVALID_HANDLE_VALUE) {
		return;
	}
	do {
		wchar_t dir[MAX_PATH], files[MAX_PATH], file[MAX_PATH];
		if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
		    (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ||
		    !path_join(dir, g.base, fd.cFileName) || !path_join(files, dir, L"*.exe")) {
			continue;
		}
		WIN32_FIND_DATAW f;
		HANDLE hf = FindFirstFileW(files, &f);
		if (hf != INVALID_HANDLE_VALUE) {
			do {
				if (path_join(file, dir, f.cFileName)) {
					remove_file(file, tries);
				}
			} while (FindNextFileW(hf, &f));
			FindClose(hf);
		}
		remove_dir(dir, tries);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
}

static bool
op_begin(void *user, const struct dxr_vendor_setup *s)
{
	(void)user;
	g.file = INVALID_HANDLE_VALUE;
	g.base[0] = g.part[0] = g.dir[0] = g.exe[0] = L'\0';
	g.running = false;
	wchar_t name[160];
	(void)_snwprintf(name, 160, L"Local\\DisplayXR-vendor-setup-%hs", s->rule->id);
	name[159] = L'\0';
	g.mutex = CreateMutexW(NULL, FALSE, name);
	if (g.mutex == NULL) {
		return false;
	}
	const DWORD w = WaitForSingleObject(g.mutex, 0);
	if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
		CloseHandle(g.mutex);
		g.mutex = NULL;
		return false;
	}
	return true;
}

//! Where downloads and runs live: g.base.
static bool
find_base(void)
{
	if (g.hooks.base_dir != NULL) {
		(void)_snwprintf(g.base, MAX_PATH, L"%ls", g.hooks.base_dir);
		g.base[MAX_PATH - 1] = L'\0';
		return true;
	}
	wchar_t *local = NULL;
	const bool ok = SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, 0, NULL, &local)) &&
	                path_join(g.base, local, L"DisplayXR\\VendorSetup");
	CoTaskMemFree(local);
	if (!ok) {
		g.base[0] = L'\0';
	}
	return ok;
}

static int
op_download(void *user, const struct dxr_vendor_setup *s)
{
	(void)user;
	if (!find_base()) {
		dxr_log("%s: no folder to download to\n", s->rule->id);
		return DXR_GET_DOWNLOAD;
	}
	(void)SHCreateDirectoryExW(NULL, g.base, NULL);
	sweep_old_runs(5);
	wchar_t leaf[80];
	(void)_snwprintf(leaf, 80, L"%hs.part", s->sha256);
	leaf[79] = L'\0';
	if (!path_join(g.part, g.base, leaf)) {
		return DXR_GET_DOWNLOAD;
	}
	const uint64_t have = dxr_os_file_size(g.part);
	ULARGE_INTEGER room;
	if (have < s->size && GetDiskFreeSpaceExW(g.base, &room, NULL, NULL) && room.QuadPart < s->size - have) {
		dxr_log("%s: not enough free disk space for the download\n", s->rule->id);
		return DXR_GET_DOWNLOAD;
	}
	const bool got = g.hooks.fetch != NULL ? g.hooks.fetch(g.hooks.user, s->url, g.part, s->size)
	                                       : dxr_http_get_file_direct(s->url, g.part, s->size);
	return got ? DXR_GET_OK : DXR_GET_DOWNLOAD;
}

static bool
op_hold(void *user, const struct dxr_vendor_setup *s)
{
	(void)user;
	uint8_t r[16];
	if (BCryptGenRandom(NULL, r, sizeof(r), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
		return false;
	}
	wchar_t leaf[64] = L"run-";
	for (int i = 0; i < 16; i++) {
		(void)_snwprintf(leaf + 4 + 2 * i, 3, L"%02x", r[i]);
	}
	leaf[36] = L'\0';
	if (!path_join(g.dir, g.base, leaf)) {
		return false;
	}
	if (!CreateDirectoryW(g.dir, NULL)) { // new, or not used
		dxr_log("%s: cannot make %ls (error %lu)\n", s->rule->id, g.dir, GetLastError());
		g.dir[0] = L'\0';
		return false;
	}
	wchar_t file[128];
	(void)_snwprintf(file, 128, L"%hs", s->file);
	file[127] = L'\0';
	if (!path_join(g.exe, g.dir, file)) {
		return false;
	}
	if (!move_file(g.part, g.exe)) {
		dxr_log("%s: cannot move the download (error %lu)\n", s->rule->id, GetLastError());
		g.exe[0] = L'\0';
		return false;
	}
	// A scanner may have the new file open for a moment.
	for (int i = 0; i < 20; i++) {
		g.file =
		    CreateFileW(g.exe, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
		if (g.file != INVALID_HANDLE_VALUE || GetLastError() != ERROR_SHARING_VIOLATION) {
			break;
		}
		Sleep(500);
	}
	if (g.file == INVALID_HANDLE_VALUE) {
		dxr_log("%s: cannot open the download (error %lu)\n", s->rule->id, GetLastError());
		return false;
	}
	return true;
}

static bool
op_measure(void *user, uint64_t *size, char sha256[65])
{
	(void)user;
	LARGE_INTEGER n;
	if (!GetFileSizeEx(g.file, &n) || n.QuadPart < 0) {
		return false;
	}
	*size = (uint64_t)n.QuadPart;
	return dxr_sha256_handle(g.file, sha256);
}

static bool
op_signer(void *user, char *cn, size_t cn_size, char *org, size_t org_size)
{
	(void)user;
	return dxr_authenticode_names_handle(g.exe, g.file, cn, cn_size, org, org_size);
}

static enum dxr_vendor_run
op_run(void *user, unsigned long *exit_code)
{
	(void)user;
	wchar_t system[MAX_PATH];
	if (GetSystemDirectoryW(system, MAX_PATH) == 0) {
		return DXR_VENDOR_RUN_FAILED;
	}
	const HRESULT co = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
	SHELLEXECUTEINFOW sei;
	memset(&sei, 0, sizeof(sei));
	sei.cbSize = sizeof(sei);
	// The handle to wait on; done before this returns; no shell message box of its own.
	sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
	sei.lpFile = g.exe;
	sei.lpDirectory = system;
	sei.nShow = SW_SHOWNORMAL;
	const BOOL started = ShellExecuteExW(&sei);
	const DWORD err = GetLastError();
	if (SUCCEEDED(co)) {
		CoUninitialize();
	}
	if (!started) {
		dxr_log("the vendor's installer was not started (error %lu)\n", err);
		return err == ERROR_CANCELLED ? DXR_VENDOR_RUN_DECLINED : DXR_VENDOR_RUN_FAILED;
	}
	if (sei.hProcess == NULL) {
		// Started, with nothing to wait on: say so rather than guess how it ends.
		g.running = true;
		return DXR_VENDOR_RUN_STILL_RUNNING;
	}
	dxr_log("the vendor's installer is open\n");
	const DWORD w = WaitForSingleObject(sei.hProcess, g.hooks.wait_ms != 0 ? g.hooks.wait_ms : VENDOR_WAIT_MS);
	DWORD code = 1;
	const bool ended = w == WAIT_OBJECT_0;
	if (ended && !GetExitCodeProcess(sei.hProcess, &code)) {
		code = 1; // not known: never read as a success
	}
	CloseHandle(sei.hProcess);
	*exit_code = code;
	g.running = !ended;
	return ended ? DXR_VENDOR_RUN_ENDED : DXR_VENDOR_RUN_STILL_RUNNING;
}

static void
op_end(void *user, bool keep)
{
	(void)user;
	if (g.file != INVALID_HANDLE_VALUE && g.file != NULL) {
		CloseHandle(g.file);
	}
	g.file = INVALID_HANDLE_VALUE;
	// An installer left running keeps its file; the next run's sweep removes it.
	if (g.exe[0] != L'\0' && !g.running) {
		if (!keep || !move_file(g.exe, g.part)) {
			remove_file(g.exe, VENDOR_TRIES);
		}
	}
	if (!keep && g.part[0] != L'\0') {
		remove_file(g.part, VENDOR_TRIES);
	}
	if (g.dir[0] != L'\0' && !g.running) {
		remove_dir(g.dir, VENDOR_TRIES);
	}
	if (g.mutex != NULL) {
		(void)ReleaseMutex(g.mutex);
		CloseHandle(g.mutex);
		g.mutex = NULL;
	}
}

void
dxr_vendor_ops_win(const struct dxr_vendor_hooks *hooks, struct dxr_vendor_ops *out)
{
	memset(&g, 0, sizeof(g));
	g.file = INVALID_HANDLE_VALUE;
	g.hooks = *hooks;
	const struct dxr_vendor_ops ops = {
	    .user = NULL,
	    .is_elevated = op_is_elevated,
	    .present = op_present,
	    .begin = op_begin,
	    .download = op_download,
	    .hold = op_hold,
	    .measure = op_measure,
	    .signer = op_signer,
	    .run = op_run,
	    .end = op_end,
	    .sleep_ms = dxr_os_sleep_ms,
	};
	*out = ops;
}

int
dxr_os_vendor_setup(const struct dxr_vendor_setup *s, bool (*present)(void *user), void *user)
{
	const struct dxr_vendor_hooks hooks = {.user = user, .present = present};
	struct dxr_vendor_ops ops;
	dxr_vendor_ops_win(&hooks, &ops);
	return dxr_vendor_setup_run(s, &ops);
}

void
dxr_vendor_sweep_win(const wchar_t *base_dir)
{
	const struct dxr_vendor_hooks hooks = {.base_dir = base_dir};
	struct dxr_vendor_ops ops;
	dxr_vendor_ops_win(&hooks, &ops);
	// Holding each setup's own lock: a run in progress keeps its folder.
	for (int i = 0;; i++) {
		const struct dxr_vendor_rule *rule = dxr_vendor_rule_at(i);
		if (rule == NULL) {
			break;
		}
		const struct dxr_vendor_setup s = {.rule = rule};
		if (!ops.begin(ops.user, &s)) {
			return;
		}
		if (find_base()) {
			sweep_old_runs(1);
		}
		ops.end(ops.user, true);
	}
}

void
dxr_os_vendor_sweep(void)
{
	if (!dxr_os_is_admin()) { // the folder is the user's: an elevated process deletes nothing in it
		dxr_vendor_sweep_win(NULL);
	}
}
