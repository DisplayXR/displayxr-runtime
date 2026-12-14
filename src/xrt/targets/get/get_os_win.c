// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get, the Windows half (get_os.h): the registry, the download
 *         cache under %ProgramData%, Authenticode, the `exe` installers and
 *         the service. Moved out of get_main.c unchanged when the engine got
 *         its Linux half (ADR-064 step 5).
 */

#include "get.h"
#include "get_core.h"
#include "get_os.h"
#include "get_terms_store.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SERIAL_KEY "SOFTWARE\\DisplayXR\\Update"
#define RECEIPT_KEY "SOFTWARE\\DisplayXR\\Catalog"

//! How long a child installer or uninstaller is waited for. One that is still
//! running after this is reported as failed; it is not killed.
#define CHILD_WAIT_MS (60u * 60u * 1000u)
//! #2841: how often run_child() says a child is still running.
#define CHILD_HEARTBEAT_MS (30u * 1000u)

static const char *
jstr(const cJSON *o, const char *k)
{
	const cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
	return cJSON_IsString(v) ? v->valuestring : NULL;
}

bool
dxr_os_is_admin(void)
{
	return IsUserAnAdmin() != FALSE;
}

void
dxr_os_sleep_ms(unsigned ms)
{
	Sleep(ms);
}

/*
 * Download cache.
 */

bool
dxr_os_downloads_dir(wchar_t *out, size_t cap, bool create)
{
	wchar_t *pd = NULL;
	if (FAILED(SHGetKnownFolderPath(&FOLDERID_ProgramData, 0, NULL, &pd))) {
		return false;
	}
	(void)_snwprintf(out, cap, L"%ls\\DisplayXR\\Downloads", pd);
	CoTaskMemFree(pd);
	if (create) {
		(void)SHCreateDirectoryExW(NULL, out, NULL);
	}
	return true;
}

void
dxr_os_asset_path(wchar_t *out, size_t cap, const wchar_t *dir, const char *sha, const char *file, const char *suffix)
{
	(void)_snwprintf(out, cap, L"%ls\\%hs-%hs%hs", dir, sha, file, suffix);
}

bool
dxr_os_out_dir(const char *utf8, wchar_t *out, size_t cap)
{
	(void)MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out, (int)cap);
	(void)SHCreateDirectoryExW(NULL, out, NULL);
	return true;
}

uint64_t
dxr_os_file_size(const wchar_t *path)
{
	WIN32_FILE_ATTRIBUTE_DATA fa;
	if (!GetFileAttributesExW(path, GetFileExInfoStandard, &fa)) {
		return 0;
	}
	return ((uint64_t)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
}

bool
dxr_os_path_exists(const wchar_t *path)
{
	return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

void
dxr_os_delete(const wchar_t *path)
{
	(void)DeleteFileW(path);
}

bool
dxr_os_rename(const wchar_t *from, const wchar_t *to)
{
	return MoveFileExW(from, to, MOVEFILE_REPLACE_EXISTING) != FALSE;
}

/*
 * Receipts: HKLM\Software\DisplayXR\Catalog\<id>, 64-bit view.
 */

static bool
receipt_id_ok(const char *id)
{
	return id != NULL && id[0] != '\0' && strlen(id) < 96 && strpbrk(id, "\\/") == NULL;
}

static void
reg_get(HKEY k, const char *name, char *out, size_t out_size)
{
	DWORD sz = (DWORD)out_size;
	out[0] = '\0';
	if (RegGetValueA(k, NULL, name, RRF_RT_REG_SZ, NULL, out, &sz) != ERROR_SUCCESS) {
		out[0] = '\0';
	}
}

bool
dxr_os_receipt_read(const char *id, struct dxr_receipt *r)
{
	memset(r, 0, sizeof(*r));
	if (!receipt_id_ok(id)) {
		return false;
	}
	char key[256];
	(void)snprintf(key, sizeof(key), RECEIPT_KEY "\\%s", id);
	HKEY k;
	if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, key, 0, KEY_QUERY_VALUE | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) {
		return false;
	}
	(void)snprintf(r->id, sizeof(r->id), "%s", id);
	reg_get(k, "Name", r->name, sizeof(r->name));
	reg_get(k, "Class", r->item_class, sizeof(r->item_class));
	reg_get(k, "Publisher", r->publisher, sizeof(r->publisher));
	reg_get(k, "Version", r->version, sizeof(r->version));
	reg_get(k, "SourceUrl", r->source_url, sizeof(r->source_url));
	reg_get(k, "Sha256", r->sha256, sizeof(r->sha256));
	reg_get(k, "File", r->file, sizeof(r->file));
	reg_get(k, "InstallTime", r->install_time, sizeof(r->install_time));
	reg_get(k, "UninstallCommand", r->uninstall, sizeof(r->uninstall));
	reg_get(k, "VersionPath", r->version_path, sizeof(r->version_path));
	reg_get(k, "Requires", r->requires_ids, sizeof(r->requires_ids));
	RegCloseKey(k);
	return r->version[0] != '\0';
}

bool
dxr_os_receipt_write(const struct dxr_receipt *r)
{
	if (!receipt_id_ok(r->id)) {
		return false;
	}
	char key[256];
	(void)snprintf(key, sizeof(key), RECEIPT_KEY "\\%s", r->id);
	HKEY k;
	if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, key, 0, NULL, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, NULL, &k, NULL) !=
	    ERROR_SUCCESS) {
		return false;
	}
	const struct
	{
		const char *name, *value;
	} v[] = {
	    {"Name", r->name},
	    {"Class", r->item_class},
	    {"Publisher", r->publisher},
	    {"Version", r->version},
	    {"SourceUrl", r->source_url},
	    {"Sha256", r->sha256},
	    {"File", r->file},
	    {"InstallTime", r->install_time},
	    {"UninstallCommand", r->uninstall},
	    {"VersionPath", r->version_path},
	    {"Requires", r->requires_ids},
	};
	bool ok = true;
	for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		ok = RegSetValueExA(k, v[i].name, 0, REG_SZ, (const BYTE *)v[i].value, (DWORD)strlen(v[i].value) + 1) ==
		         ERROR_SUCCESS &&
		     ok;
	}
	RegCloseKey(k);
	return ok;
}

void
dxr_os_receipt_delete(const char *id)
{
	char key[256];
	if (!receipt_id_ok(id)) {
		return;
	}
	(void)snprintf(key, sizeof(key), RECEIPT_KEY "\\%s", id);
	(void)RegDeleteKeyExA(HKEY_LOCAL_MACHINE, key, KEY_WOW64_64KEY, 0);
}

int
dxr_os_receipts_all(struct dxr_receipt *out, int max)
{
	HKEY k;
	int n = 0;
	if (RegOpenKeyExA(HKEY_LOCAL_MACHINE, RECEIPT_KEY, 0, KEY_ENUMERATE_SUB_KEYS | KEY_WOW64_64KEY, &k) !=
	    ERROR_SUCCESS) {
		return 0;
	}
	for (DWORD i = 0; n < max; i++) {
		char name[128];
		DWORD sz = sizeof(name);
		if (RegEnumKeyExA(k, i, name, &sz, NULL, NULL, NULL, NULL) != ERROR_SUCCESS) {
			break;
		}
		if (dxr_os_receipt_read(name, &out[n])) {
			n++;
		}
	}
	RegCloseKey(k);
	return n;
}

/*
 * Catalog serials (the rollback guard): HKLM\SOFTWARE\DisplayXR\Update, 64-bit view.
 */

bool
dxr_os_serial_read(const char *value, long long *out)
{
	char buf[32] = {0};
	DWORD sz = sizeof(buf);
	if (RegGetValueA(HKEY_LOCAL_MACHINE, SERIAL_KEY, value, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, NULL, buf,
	                 &sz) != ERROR_SUCCESS) {
		return false;
	}
	*out = _atoi64(buf);
	return true;
}

void
dxr_os_serial_write(const char *value, long long v)
{
	char buf[32] = {0};
	HKEY k;
	if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, SERIAL_KEY, 0, NULL, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, NULL, &k,
	                    NULL) == ERROR_SUCCESS) {
		(void)snprintf(buf, sizeof(buf), "%lld", v);
		(void)RegSetValueExA(k, value, 0, REG_SZ, (const BYTE *)buf, (DWORD)strlen(buf) + 1);
		RegCloseKey(k);
	}
}

/*
 * The machine, as get_core.c sees it.
 */

static bool
env_reg_sz(void *u, const char *full, char *out, size_t n)
{
	(void)u;
	return dxr_reg_read_path_sz(full, out, n);
}

static bool
env_reg_dword(void *u, const char *key, const char *value, uint32_t *out)
{
	(void)u;
	return dxr_reg_read_dword(key, value, out);
}

static bool
env_reg_key_exists(void *u, const char *key)
{
	(void)u;
	return dxr_reg_key_exists(key);
}

static bool
env_file_exists(void *u, const char *path)
{
	(void)u;
	return dxr_file_exists(path);
}

static bool
env_service_exists(void *u, const char *name)
{
	(void)u;
	return dxr_service_exists(name);
}

static bool
env_service_absent(void *u, const char *name)
{
	(void)u;
	return dxr_service_absent(name);
}

void
dxr_os_env_init(struct dxr_env *env)
{
	env->reg_sz = env_reg_sz;
	env->reg_dword = env_reg_dword;
	env->reg_key_exists = env_reg_key_exists;
	env->file_exists = env_file_exists;
	env->service_exists = env_service_exists;
	env->service_absent = env_service_absent;
}

bool
dxr_os_read_whole_file(const char *path, char **out, size_t *len)
{
	// The path is UTF-8 (the command line is read as UTF-16, see main).
	wchar_t w[2200];
	if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, w, 2200) <= 0) {
		return false;
	}
	FILE *f = _wfopen(w, L"rb");
	if (f == NULL) {
		return false;
	}
	(void)fseek(f, 0, SEEK_END);
	long n = ftell(f);
	(void)fseek(f, 0, SEEK_SET);
	if (n < 0 || n > 8 * 1024 * 1024) {
		fclose(f);
		return false;
	}
	*out = (char *)malloc((size_t)n + 1);
	*len = fread(*out, 1, (size_t)n, f);
	(*out)[*len] = '\0';
	fclose(f);
	return *len == (size_t)n;
}

/*
 * Authenticode.
 */

int
dxr_os_verify_signature(const struct dxr_catalog *c,
                        const cJSON *item,
                        const cJSON *asset,
                        const wchar_t *out_path,
                        const char *name,
                        bool allow_unsigned)
{
	char why[256];
	if (allow_unsigned) { // a test-root-key build only (dxr_dev_switches_resolve)
		dxr_log("%s: WARNING Authenticode check skipped (DXR_GET_ALLOW_UNSIGNED, test-root-key build)\n", name);
	} else {
		char cn[256];
		if (!dxr_authenticode_signer(out_path, cn, sizeof(cn))) {
			dxr_log("%s: no valid Authenticode signature -- refusing\n", name);
			return DXR_GET_VERIFY;
		}
		if (dxr_asset_check(c, item, asset, cn, why, sizeof(why)) != DXR_GET_OK) {
			dxr_log("%s: %s -- refusing\n", name, why);
			return DXR_GET_VERIFY;
		}
		dxr_log("%s: verified (sha256 ok, signed by %s)\n", name, cn);
	}
	return DXR_GET_OK;
}

/*
 * Installers.
 */

//! Runs @p cmd and waits a bounded time. @p what: "installer" / "uninstaller".
static int
run_child(const char *name, wchar_t *cmd, const char *what)
{
	dxr_log("%s: running %s %ls\n", name, what, cmd);
	STARTUPINFOW si;
	PROCESS_INFORMATION pi;
	memset(&si, 0, sizeof(si));
	si.cb = sizeof(si);
	if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		dxr_log("%s: cannot start the %s (error %lu)\n", name, what, GetLastError());
		return DXR_GET_CHILD;
	}
	// NSIS /S installers re-exec themselves from %TEMP% (the uninstaller copy
	// trick) for some paths; waiting on the parent is what NSIS documents as
	// sufficient for a plain installer. The wait is bounded: a child that is
	// still running after an hour is hung, and this tool is run by installers
	// that are themselves being waited for.
	//
	// #2841: a line every CHILD_HEARTBEAT_MS while the child runs. A component
	// installer run with /S prints nothing, and the runtime installer waits on
	// this process with nsExec /TIMEOUT, which counts time without OUTPUT: the
	// heartbeat is what tells it "alive, still installing" apart from "hung".
	DWORD code = 1;
	DWORD waited = 0;
	DWORD w = WAIT_TIMEOUT;
	while (waited < CHILD_WAIT_MS) {
		w = WaitForSingleObject(pi.hProcess, CHILD_HEARTBEAT_MS);
		if (w != WAIT_TIMEOUT) {
			break;
		}
		waited += CHILD_HEARTBEAT_MS;
		dxr_log("%s: the %s is still running (%u s)\n", name, what, (unsigned)(waited / 1000u));
	}
	if (w != WAIT_OBJECT_0) {
		dxr_log("%s: the %s is still running after %u minutes -- not waiting any longer\n", name, what,
		        CHILD_WAIT_MS / 60000u);
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
		return DXR_GET_CHILD;
	}
	(void)GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	if (code != 0) {
		dxr_log("%s: %s exited with %lu\n", name, what, code);
		return DXR_GET_CHILD;
	}
	return DXR_GET_OK;
}

int
dxr_os_run_installer(const char *name, const wchar_t *path, const cJSON *asset, bool reinstall)
{
	(void)reinstall; // an `exe` installer decides that itself
	const cJSON *ins = cJSON_GetObjectItemCaseSensitive(asset, "installer");
	const cJSON *args = cJSON_GetObjectItemCaseSensitive(ins, "args");
	static wchar_t cmd[4096];
	int n = _snwprintf(cmd, 4096, L"\"%ls\"", path);
	const cJSON *a;
	cJSON_ArrayForEach(a, args)
	{
		if (cJSON_IsString(a) && n > 0 && n < 4000) {
			n += _snwprintf(cmd + n, 4096 - n, L" %hs", a->valuestring);
		}
	}
	int r = run_child(name, cmd, "installer");
	if (r == DXR_GET_OK) {
		dxr_log("%s: installed\n", name);
	}
	return r;
}

void
dxr_os_uninstall_command(const cJSON *asset, char *out, size_t cap)
{
	// The uninstall command is read NOW, from where the component's installer
	// just wrote it, so `uninstall` needs no catalog (and works offline).
	const cJSON *un = cJSON_GetObjectItemCaseSensitive(asset, "uninstall");
	const char *kind = jstr(un, "kind"), *path = jstr(un, "path");
	char cmd[768];
	out[0] = '\0';
	if (kind != NULL && strcmp(kind, "registry_command") == 0 && path != NULL &&
	    (dxr_reg_read_path_sz(path, cmd, sizeof(cmd)) || dxr_reg_read_path_sz_32(path, cmd, sizeof(cmd))) &&
	    cmd[0] != '\0') {
		size_t l = (size_t)snprintf(out, cap, "%s", cmd);
		const cJSON *a;
		cJSON_ArrayForEach(a, cJSON_GetObjectItemCaseSensitive(un, "args"))
		{
			if (cJSON_IsString(a) && l < cap) {
				l += (size_t)snprintf(out + l, cap - l, " %s", a->valuestring);
			}
		}
	}
}

int
dxr_os_run_uninstaller(const char *name, const char *command)
{
	static wchar_t cmd[2048];
	(void)_snwprintf(cmd, 2048, L"%hs", command);
	return run_child(name, cmd, "uninstaller");
}

/*
 * The service.
 */

//! Stops the service and its satellites. Returns true when a running
//! displayxr-service.exe was found, so a failed install can put it back (#2713).
bool
dxr_os_stop_service(void)
{
	bool was_running = false;
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snap == INVALID_HANDLE_VALUE) {
		return false;
	}
	PROCESSENTRY32W pe;
	pe.dwSize = sizeof(pe);
	for (BOOL more = Process32FirstW(snap, &pe); more; more = Process32NextW(snap, &pe)) {
		// The satellites map plug-in DLLs too (the conversion host loads the
		// vendor's conversion DLL), and they are not job-bound to the service
		// (#969), so they can outlive it.
		if (_wcsicmp(pe.szExeFile, L"displayxr-service.exe") != 0 &&
		    _wcsicmp(pe.szExeFile, L"displayxr-conversion-host.exe") != 0 &&
		    _wcsicmp(pe.szExeFile, L"displayxr-tracking-host.exe") != 0) {
			continue;
		}
		if (_wcsicmp(pe.szExeFile, L"displayxr-service.exe") == 0) {
			was_running = true;
		}
		HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
		if (h != NULL) {
			dxr_log("stopping %ls (pid %lu)\n", pe.szExeFile, pe.th32ProcessID);
			(void)TerminateProcess(h, 0);
			(void)WaitForSingleObject(h, 5000);
			CloseHandle(h);
		}
	}
	CloseHandle(snap);
	return was_running;
}

static int
kill_named(const wchar_t *const *names, int n_names)
{
	int found = 0;
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snap == INVALID_HANDLE_VALUE) {
		return 0;
	}
	PROCESSENTRY32W pe;
	pe.dwSize = sizeof(pe);
	for (BOOL more = Process32FirstW(snap, &pe); more; more = Process32NextW(snap, &pe)) {
		bool match = false;
		for (int i = 0; i < n_names; i++) {
			match = match || _wcsicmp(pe.szExeFile, names[i]) == 0;
		}
		if (!match) {
			continue;
		}
		found++;
		HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
		if (h != NULL) {
			dxr_log("stopping %ls (pid %lu)\n", pe.szExeFile, pe.th32ProcessID);
			(void)TerminateProcess(h, 0);
			(void)WaitForSingleObject(h, 5000);
			CloseHandle(h);
		}
	}
	CloseHandle(snap);
	return found;
}

bool
dxr_os_quiesce_service(void)
{
	static const wchar_t *const service[] = {L"displayxr-service.exe"};
	static const wchar_t *const hosts[] = {L"displayxr-conversion-host.exe", L"displayxr-tracking-host.exe"};
	bool was_running = false;
	for (int i = 0; i < 5; i++) {
		const int s = kill_named(service, 1);
		const int h = kill_named(hosts, 2);
		was_running = was_running || s > 0;
		if (s == 0 && h == 0) {
			break;
		}
		Sleep(200);
	}
	return was_running;
}

bool
dxr_os_update_mark(const char *name, const char *build)
{
	if (!dxr_terms_name_ok(name)) {
		return false;
	}
	HKEY k;
	if (build == NULL) {
		LSTATUS e =
		    RegOpenKeyExA(HKEY_LOCAL_MACHINE, DXR_PENDING_UPDATES_KEY, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, &k);
		if (e == ERROR_FILE_NOT_FOUND) {
			return true;
		}
		if (e != ERROR_SUCCESS) {
			return false;
		}
		e = RegDeleteValueA(k, name);
		RegCloseKey(k);
		return e == ERROR_SUCCESS || e == ERROR_FILE_NOT_FOUND;
	}
	if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, DXR_PENDING_UPDATES_KEY, 0, NULL, 0, KEY_SET_VALUE | KEY_WOW64_64KEY,
	                    NULL, &k, NULL) != ERROR_SUCCESS) {
		return false;
	}
	// On disk before the installer starts: a power cut must not lose it.
	const bool ok =
	    RegSetValueExA(k, name, 0, REG_SZ, (const BYTE *)build, (DWORD)strlen(build) + 1) == ERROR_SUCCESS &&
	    RegFlushKey(k) == ERROR_SUCCESS;
	RegCloseKey(k);
	return ok;
}

//! Starts the service the way the runtime installer does (#1478): through the
//! user's explorer.exe, so it runs at Medium integrity even though dxr-get is
//! elevated. A High-integrity service would lock every Medium app out of IPC.
void
dxr_os_start_service(void)
{
	char dir[MAX_PATH];
	if (!dxr_reg_read_path_sz("HKLM\\SOFTWARE\\DisplayXR\\Runtime\\InstallPath", dir, sizeof(dir))) {
		return;
	}
	wchar_t exe[MAX_PATH], cmd[MAX_PATH + 32], win[MAX_PATH];
	(void)_snwprintf(exe, MAX_PATH, L"%hs\\displayxr-service.exe", dir);
	if (GetFileAttributesW(exe) == INVALID_FILE_ATTRIBUTES) {
		return;
	}
	(void)GetWindowsDirectoryW(win, MAX_PATH);
	(void)_snwprintf(cmd, MAX_PATH + 32, L"\"%ls\\explorer.exe\" \"%ls\"", win, exe);
	STARTUPINFOW si;
	PROCESS_INFORMATION pi;
	memset(&si, 0, sizeof(si));
	si.cb = sizeof(si);
	if (CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
		dxr_log("started DisplayXR service via explorer.exe\n");
		CloseHandle(pi.hProcess);
		CloseHandle(pi.hThread);
	}
}

/*
 * Third-party licence acceptance (dxr-get.md § Third-party licence acceptance).
 */

bool
dxr_os_terms_supported(void)
{
	return true;
}

bool
dxr_os_terms_keep_copy(
    const char *sha256, const void *text, size_t len, char *path_out, size_t path_cap, char *why, size_t why_cap)
{
	wchar_t w[MAX_PATH];
	if (path_cap > 0) {
		path_out[0] = '\0';
	}
	if (!dxr_terms_keep_copy(NULL, sha256, text, len, w, MAX_PATH, why, why_cap)) {
		return false;
	}
	if (WideCharToMultiByte(CP_UTF8, 0, w, -1, path_out, (int)path_cap, NULL, NULL) <= 0) {
		path_out[0] = '\0'; // kept; only its name cannot be given
	}
	return true;
}

//! UTF-8 -> a REG_SZ value of @p k (the W API: a user or a path may be outside the ANSI code page).
static bool
reg_set_utf8(HKEY k, const char *name, const char *value)
{
	wchar_t wname[64], wvalue[1024];
	if (MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, 64) <= 0 ||
	    MultiByteToWideChar(CP_UTF8, 0, value != NULL ? value : "", -1, wvalue, 1024) <= 0) {
		return false;
	}
	return RegSetValueExW(k, wname, 0, REG_SZ, (const BYTE *)wvalue,
	                      (DWORD)((wcslen(wvalue) + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

/*
 * Who accepted: the user of the interactive session this engine runs in (an
 * elevated engine started through UAC, even over the shoulder, is in that
 * user's session; AcceptedBySource "session"). An engine started by a service
 * or deployment tool runs as SYSTEM in session 0 and showed nobody the text:
 * the acceptance came on its command line, so AcceptedBySource is "flag" and
 * AcceptedBy is the account the engine runs as (whoever deployed it), never a
 * console user who did nothing. The account the engine runs as, and what the
 * front end claims (`--accepted-by`), are also recorded apart.
 */
int
dxr_os_terms_record(
    const struct dxr_terms_evidence *e, char *who, size_t who_cap, const char **source, uint32_t *session)
{
	char key[320], sid[16], proc[300];
	(void)snprintf(key, sizeof(key), DXR_ACCEPTED_TERMS_KEY "\\%s", e->name);
	struct dxr_session_user own, console;
	dxr_session_users(&own, &console);
	*session = 0;
	*source = dxr_accepter_pick(&own, who, who_cap, session);
	(void)snprintf(sid, sizeof(sid), "%lu", (unsigned long)*session);
	if (!dxr_process_user(proc, sizeof(proc))) {
		(void)snprintf(proc, sizeof(proc), "%s", "unknown");
	}
	if (who[0] == '\0' && who_cap > 0) {
		(void)snprintf(who, who_cap, "%s", proc); // "flag": the account that ran the engine with it
	}
	HKEY k;
	if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, key, 0, NULL, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, NULL, &k, NULL) !=
	    ERROR_SUCCESS) {
		return -1;
	}
	const struct
	{
		const char *name, *value;
	} v[] = {
	    {"Sha256", e->sha256},
	    {"Url", e->url},
	    {"TextPath", e->text_path},
	    {"AcceptedAt", e->accepted_at},
	    {"AcceptedBy", who},
	    {"AcceptedBySource", *source},
	    {"SessionId", sid},
	    {"ProcessUser", proc},
	    {"FrontEnd", e->front_end != NULL && e->front_end[0] ? e->front_end : "dxr-get"},
	    {"ForItem", e->for_item},
	    {"Version", e->version},
	};
	bool ok = true;
	for (size_t i = 0; i < sizeof(v) / sizeof(v[0]); i++) {
		ok = reg_set_utf8(k, v[i].name, v[i].value) && ok;
	}
	// The front end's word for who it was: a hint, kept apart; never one left from an earlier acceptance.
	if (e->claimed_by != NULL && e->claimed_by[0] != '\0') {
		ok = reg_set_utf8(k, "ClaimedBy", e->claimed_by) && ok;
	} else {
		(void)RegDeleteValueA(k, "ClaimedBy");
	}
	if (!ok) {
		// Evidence in part is no evidence: without its Sha256 the text is asked
		// for again next time, instead of counting as accepted on a broken record.
		(void)RegDeleteValueA(k, "Sha256");
	}
	RegCloseKey(k);
	return ok ? 1 : 0;
}

/*
 * The command line is read as UTF-16 and handed on as UTF-8. The C runtime's
 * `argv` is in the ANSI code page, which cannot hold every path: a front end
 * passes `--catalog C:\\Users\\<a name outside the code page>\\cat.json`.
 */
int
main(void)
{
	int argc = 0;
	wchar_t **wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
	if (wargv == NULL || argc < 1) {
		return DXR_GET_USAGE;
	}
	char **argv = (char **)calloc((size_t)argc + 1, sizeof(char *));
	if (argv == NULL) {
		return DXR_GET_USAGE;
	}
	for (int i = 0; i < argc; i++) {
		const int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, NULL, 0, NULL, NULL);
		argv[i] = (char *)calloc(n > 0 ? (size_t)n : 1, 1);
		if (argv[i] == NULL ||
		    (n > 0 && WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, argv[i], n, NULL, NULL) <= 0)) {
			return DXR_GET_USAGE;
		}
	}
	LocalFree(wargv);
	// argv lives for the whole run: the option parser keeps pointers into it.
	return dxr_main(argc, argv);
}
