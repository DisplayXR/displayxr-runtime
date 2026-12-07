// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  `displayxr-cli report`: the machine half (cli_report.h) — the names
 *         to redact, the OS version, elevation, install markers, log files.
 * @ingroup targets_cli
 */

#include "cli_report.h"

#include <cjson/cJSON.h>

#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>
#else
#include <dirent.h>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif


void
cli_report_redact_from_identity(struct cli_report_redact *r, const struct cli_report_identity *id)
{
	memset(r, 0, sizeof(*r));
	for (int i = 0; i < CLI_REPORT_REDACT_MAX_PATHS; i++) {
		r->profile_paths[i] = id->profile[i][0] != '\0' ? id->profile[i] : NULL;
	}
	r->user = id->user[0] != '\0' ? id->user : NULL;
	r->host = id->host[0] != '\0' ? id->host : NULL;
}


#ifdef _WIN32

/*
 *
 * Windows.
 *
 */

static void
to_u8(const wchar_t *w, char *out, size_t cap)
{
	if (cap == 0) {
		return;
	}
	out[0] = '\0';
	if (w != NULL && WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL) == 0) {
		out[0] = '\0';
	}
}

static bool
to_w(const char *s, wchar_t *out, size_t cap)
{
	return MultiByteToWideChar(CP_UTF8, 0, s, -1, out, (int)cap) > 0;
}

//! A REG_SZ / REG_EXPAND_SZ from HKLM, 64-bit view, as UTF-8.
static bool
reg_sz(const wchar_t *subkey, const wchar_t *value, char *out, size_t cap)
{
	out[0] = '\0';
	HKEY k;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) {
		return false;
	}
	wchar_t buf[1024];
	DWORD type = 0, bytes = sizeof(buf) - sizeof(wchar_t);
	LONG rc = RegQueryValueExW(k, value, NULL, &type, (LPBYTE)buf, &bytes);
	RegCloseKey(k);
	if (rc != ERROR_SUCCESS || (type != REG_SZ && type != REG_EXPAND_SZ)) {
		return false;
	}
	buf[bytes / sizeof(wchar_t)] = L'\0';
	to_u8(buf, out, cap);
	return out[0] != '\0';
}

static bool
reg_dword(const wchar_t *subkey, const wchar_t *value, DWORD *out)
{
	HKEY k;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, KEY_READ | KEY_WOW64_64KEY, &k) != ERROR_SUCCESS) {
		return false;
	}
	DWORD type = 0, bytes = sizeof(*out);
	LONG rc = RegQueryValueExW(k, value, NULL, &type, (LPBYTE)out, &bytes);
	RegCloseKey(k);
	return rc == ERROR_SUCCESS && type == REG_DWORD;
}

void
cli_report_os_identity(struct cli_report_identity *id)
{
	memset(id, 0, sizeof(*id));
	wchar_t w[MAX_PATH];
	if (SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_PROFILE, NULL, 0, w))) {
		to_u8(w, id->profile[0], sizeof(id->profile[0]));
		// The 8.3 spelling (C:\Users\JOHNDO~1) shows up in %TEMP% paths.
		wchar_t s[MAX_PATH];
		DWORD n = GetShortPathNameW(w, s, MAX_PATH);
		if (n > 0 && n < MAX_PATH && wcscmp(s, w) != 0) {
			to_u8(s, id->profile[1], sizeof(id->profile[1]));
		}
	}
	DWORD n = MAX_PATH;
	if (GetUserNameW(w, &n)) {
		to_u8(w, id->user, sizeof(id->user));
	}
	n = MAX_PATH;
	if (GetComputerNameExW(ComputerNameDnsHostname, w, &n)) {
		to_u8(w, id->host, sizeof(id->host));
	} else {
		n = MAX_PATH;
		if (GetComputerNameW(w, &n)) {
			to_u8(w, id->host, sizeof(id->host));
		}
	}
}

cJSON *
cli_report_os_describe(void)
{
	static const wchar_t *cv = L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
	cJSON *o = cJSON_CreateObject();
	char product[256], display[64], build[64];
	reg_sz(cv, L"ProductName", product, sizeof(product));
	reg_sz(cv, L"DisplayVersion", display, sizeof(display));
	reg_sz(cv, L"CurrentBuildNumber", build, sizeof(build));
	DWORD ubr = 0;
	const bool have_ubr = reg_dword(cv, L"UBR", &ubr);
	// Windows 11 still says "Windows 10" in ProductName; the build number decides.
	if (atoi(build) >= 22000 && strncmp(product, "Windows 10", 10) == 0) {
		char fixed[256];
		snprintf(fixed, sizeof(fixed), "Windows 11%s", product + 10);
		snprintf(product, sizeof(product), "%s", fixed);
	}
	char full_build[96];
	if (have_ubr) {
		snprintf(full_build, sizeof(full_build), "%s.%lu", build, (unsigned long)ubr);
	} else {
		snprintf(full_build, sizeof(full_build), "%s", build);
	}
	cJSON_AddStringToObject(o, "name", product[0] != '\0' ? product : "Windows");
	cJSON_AddStringToObject(o, "version", display);
	cJSON_AddStringToObject(o, "build", full_build);
	SYSTEM_INFO si;
	GetNativeSystemInfo(&si);
	const char *arch = si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64   ? "x64"
	                   : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? "arm64"
	                   : si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_INTEL ? "x86"
	                                                                               : "unknown";
	cJSON_AddStringToObject(o, "arch", arch);
	return o;
}

bool
cli_report_os_is_elevated(void)
{
	HANDLE tok = NULL;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) {
		return false;
	}
	TOKEN_ELEVATION e;
	DWORD n = 0;
	const bool ok = GetTokenInformation(tok, TokenElevation, &e, sizeof(e), &n) != 0;
	CloseHandle(tok);
	return ok && e.TokenIsElevated != 0;
}

//! One HKLM version marker the installers write (scripts/gen_catalog.py `registry_version`).
struct marker
{
	const char *id;
	const char *name;
	const wchar_t *key;
	const wchar_t *value;
};

static const struct marker k_markers[] = {
    {"runtime", "DisplayXR runtime", L"Software\\DisplayXR\\Runtime", L"Version"},
    {"leia_plugin", "Leia SR display plug-in", L"Software\\DisplayXR\\Plugins\\LeiaSR", L"Version"},
    {"conversion_open", "Open conversion provider", L"Software\\DisplayXR\\Plugins\\OpenConversion", L"Version"},
    {"leia_conversion", "Leia conversion provider", L"Software\\DisplayXR\\Plugins\\LeiaConversion", L"Version"},
    {"ultraleap", "Ultraleap input provider", L"Software\\DisplayXR\\Plugins\\Ultraleap", L"Version"},
    {"tracking_open", "Open tracking provider", L"Software\\DisplayXR\\Plugins\\OpenTracking", L"Version"},
    {"shell", "DisplayXR Shell", L"Software\\DisplayXR\\WorkspaceControllers\\shell", L"Version"},
    {"model_builder_open", "Open model builder", L"Software\\DisplayXR\\ModelBuilders\\open-model-builder", L"Version"},
    {"gaussiansplat_demo", "Gaussian splat demo", L"Software\\DisplayXR\\Demos\\GaussianSplat", L"Version"},
    {"modelviewer_demo", "Model viewer demo", L"Software\\DisplayXR\\Demos\\ModelViewer", L"Version"},
    {"mediaplayer_demo", "Media player demo", L"Software\\DisplayXR\\Demos\\MediaPlayer", L"Version"},
    {"avatar_demo", "Avatar demo", L"Software\\DisplayXR\\Demos\\Avatar", L"Version"},
    {"earthview_demo", "Earth view demo", L"Software\\DisplayXR\\Demos\\EarthView", L"Version"},
};

static void
add_source(cJSON *o, const wchar_t *key, const wchar_t *value)
{
	char k[512], v[128], src[700];
	to_u8(key, k, sizeof(k));
	to_u8(value, v, sizeof(v));
	snprintf(src, sizeof(src), "HKLM\\%s\\%s", k, v);
	cJSON_AddStringToObject(o, "source", src);
}

static cJSON *
marker_json(const char *id, const char *name, const wchar_t *key, const wchar_t *value)
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "id", id);
	cJSON_AddStringToObject(o, "name", name);
	char v[256];
	const bool have = reg_sz(key, value, v, sizeof(v));
	cJSON_AddBoolToObject(o, "present", have);
	cJSON_AddStringToObject(o, "version", have ? v : "absent");
	add_source(o, key, value);
	return o;
}

/*!
 * The Leia SR platform (the vendor's own runtime, which the Leia plug-in
 * drives): its install key, else its Add/Remove Programs entry (a 32-bit
 * installer, so under WOW6432Node). The same two places the catalog's
 * prerequisite detection reads (scripts/gen_catalog.py).
 */
static cJSON *
leiasr_platform_json(void)
{
	static const wchar_t *k1 = L"SOFTWARE\\LeiaInc\\LeiaSR\\Install";
	static const wchar_t *k2 =
	    L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Simulated Reality Platform";
	cJSON *o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "id", "leiasr_runtime");
	cJSON_AddStringToObject(o, "name", "Leia SR platform runtime");
	char v[256];
	if (reg_sz(k1, L"InstalledVersion", v, sizeof(v))) {
		cJSON_AddBoolToObject(o, "present", true);
		cJSON_AddStringToObject(o, "version", v);
		add_source(o, k1, L"InstalledVersion");
	} else if (reg_sz(k2, L"DisplayVersion", v, sizeof(v))) {
		cJSON_AddBoolToObject(o, "present", true);
		cJSON_AddStringToObject(o, "version", v);
		add_source(o, k2, L"DisplayVersion");
	} else {
		cJSON_AddBoolToObject(o, "present", false);
		cJSON_AddStringToObject(o, "version", "absent");
		cJSON_AddStringToObject(o, "source", "none");
	}
	return o;
}

/*!
 * The DisplayXR Browser: the key its installer writes
 * (`HKLM\Software\DisplayXR\Browser`: Version, InstallPath, RuntimeMinVersion,
 * RuntimeTooOld, RuntimeTooOldInstalled), else its Add/Remove Programs entry
 * (`...\Uninstall\DisplayXR Browser`, DisplayVersion).
 */
static cJSON *
browser_json(void)
{
	static const wchar_t *k = L"Software\\DisplayXR\\Browser";
	static const wchar_t *arp = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\DisplayXR Browser";
	cJSON *o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "id", "browser");
	cJSON_AddStringToObject(o, "name", "DisplayXR Browser");
	char v[1024];
	if (reg_sz(k, L"Version", v, sizeof(v))) {
		cJSON_AddBoolToObject(o, "present", true);
		cJSON_AddStringToObject(o, "version", v);
		add_source(o, k, L"Version");
	} else if (reg_sz(arp, L"DisplayVersion", v, sizeof(v))) {
		cJSON_AddBoolToObject(o, "present", true);
		cJSON_AddStringToObject(o, "version", v);
		add_source(o, arp, L"DisplayVersion");
	} else {
		cJSON_AddBoolToObject(o, "present", false);
		cJSON_AddStringToObject(o, "version", "absent");
		cJSON_AddStringToObject(o, "source", "none");
		return o;
	}
	static const struct
	{
		const wchar_t *value;
		const char *json;
	} extra[] = {
	    {L"InstallPath", "install_path"},
	    {L"RuntimeMinVersion", "runtime_min_version"},
	    {L"RuntimeTooOld", "runtime_too_old"},
	    {L"RuntimeTooOldInstalled", "runtime_too_old_installed"},
	};
	for (size_t i = 0; i < sizeof(extra) / sizeof(extra[0]); i++) {
		if (reg_sz(k, extra[i].value, v, sizeof(v))) {
			cJSON_AddStringToObject(o, extra[i].json, v);
		}
	}
	return o;
}

cJSON *
cli_report_os_install_markers(void)
{
	cJSON *arr = cJSON_CreateArray();
	for (size_t i = 0; i < sizeof(k_markers) / sizeof(k_markers[0]); i++) {
		cJSON_AddItemToArray(
		    arr, marker_json(k_markers[i].id, k_markers[i].name, k_markers[i].key, k_markers[i].value));
	}
	cJSON_AddItemToArray(arr, browser_json());
	cJSON_AddItemToArray(arr, leiasr_platform_json());
	return arr;
}

int
cli_report_os_log_dirs(char dirs[][1024], int cap)
{
	int n = 0;
	wchar_t w[MAX_PATH];
	if (n < cap && SUCCEEDED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, w))) {
		char u8[1024];
		to_u8(w, u8, sizeof(u8));
		snprintf(dirs[n++], 1024, "%s\\DisplayXR", u8);
	}
	// A sandboxed process that cannot write there logs to its %TEMP% (u_file_logging.c).
	DWORD len = GetTempPathW(MAX_PATH, w);
	if (n < cap && len > 0 && len < MAX_PATH) {
		while (len > 3 && (w[len - 1] == L'\\' || w[len - 1] == L'/')) {
			w[--len] = L'\0';
		}
		to_u8(w, dirs[n], 1024);
		n++;
	}
	return n;
}

static int64_t
filetime_to_unix(FILETIME ft)
{
	ULARGE_INTEGER u;
	u.LowPart = ft.dwLowDateTime;
	u.HighPart = ft.dwHighDateTime;
	return (int64_t)(u.QuadPart / 10000000ULL) - 11644473600LL;
}

static int
scan_logs_pattern(const char *dir, const char *glob, struct cli_report_log *logs, int n, int cap)
{
	wchar_t pattern[MAX_PATH + 16];
	char pat_u8[1100];
	snprintf(pat_u8, sizeof(pat_u8), "%s\\%s", dir, glob);
	if (!to_w(pat_u8, pattern, MAX_PATH + 16)) {
		return n;
	}
	WIN32_FIND_DATAW fd;
	HANDLE h = FindFirstFileW(pattern, &fd);
	if (h == INVALID_HANDLE_VALUE) {
		return n;
	}
	do {
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
			continue;
		}
		char name[256];
		to_u8(fd.cFileName, name, sizeof(name));
		char exe[128];
		const enum cli_report_log_kind kind = cli_report_log_classify(name, exe, sizeof(exe));
		if (kind == CLI_REPORT_LOG_NONE || n >= cap) {
			continue;
		}
		struct cli_report_log *l = &logs[n++];
		memset(l, 0, sizeof(*l));
		snprintf(l->path, sizeof(l->path), "%s\\%s", dir, name);
		snprintf(l->name, sizeof(l->name), "%s", name);
		snprintf(l->exe, sizeof(l->exe), "%s", exe);
		l->kind = kind;
		l->size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
		l->mtime = filetime_to_unix(fd.ftLastWriteTime);
	} while (FindNextFileW(h, &fd));
	FindClose(h);
	return n;
}

int
cli_report_os_scan_logs(const char *dir, struct cli_report_log *logs, int n, int cap)
{
	n = scan_logs_pattern(dir, "*.log", logs, n, cap);
	// A satellite host's rotated stdout / stderr file does not end in .log (#2975).
	return scan_logs_pattern(dir, "DisplayXR_*.stderr.log.1", logs, n, cap);
}

char *
cli_report_os_read_tail(const char *path, uint64_t max_bytes, size_t *out_len)
{
	wchar_t w[MAX_PATH * 2];
	if (!to_w(path, w, MAX_PATH * 2)) {
		return NULL;
	}
	// Shared: the service is still writing its log.
	HANDLE h = CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
	                       OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE) {
		return NULL;
	}
	LARGE_INTEGER size;
	if (!GetFileSizeEx(h, &size)) {
		CloseHandle(h);
		return NULL;
	}
	uint64_t want = (uint64_t)size.QuadPart < max_bytes ? (uint64_t)size.QuadPart : max_bytes;
	LARGE_INTEGER at;
	at.QuadPart = size.QuadPart - (LONGLONG)want;
	if (!SetFilePointerEx(h, at, NULL, FILE_BEGIN)) {
		CloseHandle(h);
		return NULL;
	}
	char *buf = malloc((size_t)want + 1);
	if (buf == NULL) {
		CloseHandle(h);
		return NULL;
	}
	size_t got = 0;
	while (got < want) {
		DWORD chunk = (DWORD)((want - got) > (1u << 20) ? (1u << 20) : (want - got));
		DWORD r = 0;
		if (!ReadFile(h, buf + got, chunk, &r, NULL) || r == 0) {
			break;
		}
		got += r;
	}
	CloseHandle(h);
	buf[got] = '\0';
	if (out_len != NULL) {
		*out_len = got;
	}
	return buf;
}

FILE *
cli_report_os_temp_file(char *path, size_t cap)
{
	wchar_t dir[MAX_PATH], file[MAX_PATH];
	if (GetTempPathW(MAX_PATH, dir) == 0 || GetTempFileNameW(dir, L"dxr", 0, file) == 0) {
		return NULL;
	}
	to_u8(file, path, cap);
	FILE *f = _wfopen(file, L"w+b");
	if (f == NULL) {
		DeleteFileW(file);
	}
	return f;
}

FILE *
cli_report_os_fopen(const char *path, const char *mode)
{
	wchar_t w[MAX_PATH * 2], m[8];
	if (!to_w(path, w, MAX_PATH * 2) || !to_w(mode, m, 8)) {
		return NULL;
	}
	return _wfopen(w, m);
}

void
cli_report_os_remove(const char *path)
{
	wchar_t w[MAX_PATH * 2];
	if (to_w(path, w, MAX_PATH * 2)) {
		DeleteFileW(w);
	}
}

#else // !_WIN32

/*
 *
 * macOS and Linux.
 *
 */

void
cli_report_os_identity(struct cli_report_identity *id)
{
	memset(id, 0, sizeof(*id));
	const char *home = getenv("HOME");
	struct passwd *pw = getpwuid(getuid());
	if ((home == NULL || home[0] == '\0') && pw != NULL) {
		home = pw->pw_dir;
	}
	if (home != NULL) {
		snprintf(id->profile[0], sizeof(id->profile[0]), "%s", home);
		char real[1024];
		if (realpath(home, real) != NULL && strcmp(real, home) != 0) {
			snprintf(id->profile[1], sizeof(id->profile[1]), "%s", real);
		}
	}
	if (pw != NULL && pw->pw_name != NULL) {
		snprintf(id->user, sizeof(id->user), "%s", pw->pw_name);
	}
	char host[256];
	if (gethostname(host, sizeof(host)) == 0) {
		host[sizeof(host) - 1] = '\0';
		// "box.local" / "box.example.org": the first label is what logs print.
		char *dot = strchr(host, '.');
		if (dot != NULL) {
			*dot = '\0';
		}
		snprintf(id->host, sizeof(id->host), "%s", host);
	}
}

#ifndef __APPLE__
//! The value of `KEY=value` / `KEY="value"` in a small key-value file (os-release).
static bool
kv_file(const char *path, const char *key, char *out, size_t cap)
{
	FILE *f = fopen(path, "r");
	if (f == NULL) {
		return false;
	}
	char line[512];
	const size_t kl = strlen(key);
	bool found = false;
	while (!found && fgets(line, sizeof(line), f) != NULL) {
		if (strncmp(line, key, kl) == 0 && line[kl] == '=') {
			char *v = line + kl + 1;
			v[strcspn(v, "\r\n")] = '\0';
			size_t n = strlen(v);
			if (n >= 2 && v[0] == '"' && v[n - 1] == '"') {
				v[n - 1] = '\0';
				v++;
			}
			snprintf(out, cap, "%s", v);
			found = true;
		}
	}
	fclose(f);
	return found;
}

#else
//! `<key>NAME</key><string>VALUE</string>` from a plist (SystemVersion.plist).
static bool
plist_string(const char *path, const char *key, char *out, size_t cap)
{
	FILE *f = fopen(path, "r");
	if (f == NULL) {
		return false;
	}
	char text[8192];
	const size_t n = fread(text, 1, sizeof(text) - 1, f);
	fclose(f);
	text[n] = '\0';
	char pat[128];
	snprintf(pat, sizeof(pat), "<key>%s</key>", key);
	const char *k = strstr(text, pat);
	const char *s = k != NULL ? strstr(k, "<string>") : NULL;
	const char *e = s != NULL ? strstr(s, "</string>") : NULL;
	if (e == NULL) {
		return false;
	}
	s += 8;
	snprintf(out, cap, "%.*s", (int)(e - s), s);
	return true;
}
#endif

cJSON *
cli_report_os_describe(void)
{
	cJSON *o = cJSON_CreateObject();
	struct utsname u;
	const bool have_u = uname(&u) == 0;
	char name[256] = "", version[128] = "";
#ifdef __APPLE__
	plist_string("/System/Library/CoreServices/SystemVersion.plist", "ProductName", name, sizeof(name));
	plist_string("/System/Library/CoreServices/SystemVersion.plist", "ProductVersion", version, sizeof(version));
#else
	kv_file("/etc/os-release", "PRETTY_NAME", name, sizeof(name));
	kv_file("/etc/os-release", "VERSION_ID", version, sizeof(version));
#endif
	if (name[0] == '\0' && have_u) {
		snprintf(name, sizeof(name), "%s", u.sysname);
	}
	cJSON_AddStringToObject(o, "name", name);
	cJSON_AddStringToObject(o, "version", version);
	cJSON_AddStringToObject(o, "build", have_u ? u.release : "");
	cJSON_AddStringToObject(o, "arch", have_u ? u.machine : "");
	return o;
}

bool
cli_report_os_is_elevated(void)
{
	return geteuid() == 0;
}

cJSON *
cli_report_os_install_markers(void)
{
	// The HKLM install markers are a Windows-installer concept.
	return cJSON_CreateArray();
}

int
cli_report_os_log_dirs(char dirs[][1024], int cap)
{
	int n = 0;
#ifndef __APPLE__
	const char *state = getenv("XDG_STATE_HOME");
	const char *home = getenv("HOME");
	if (n < cap && state != NULL && state[0] != '\0') {
		snprintf(dirs[n++], 1024, "%s/displayxr", state);
	} else if (n < cap && home != NULL && home[0] != '\0') {
		snprintf(dirs[n++], 1024, "%s/.local/state/displayxr", home);
	}
#else
	// The satellite hosts' logs and stdout / stderr files (conv_host_log.c, service_spawn.c).
	const char *home = getenv("HOME");
	if (n < cap && home != NULL && home[0] == '/') {
		snprintf(dirs[n++], 1024, "%s/Library/Logs/DisplayXR", home);
	}
#endif
	// macOS: the service LaunchAgent writes /tmp/displayxr-service.{out,err}.log.
	if (n < cap) {
		snprintf(dirs[n++], 1024, "/tmp");
	}
	return n;
}

int
cli_report_os_scan_logs(const char *dir, struct cli_report_log *logs, int n, int cap)
{
	DIR *d = opendir(dir);
	if (d == NULL) {
		return n;
	}
	struct dirent *e;
	while ((e = readdir(d)) != NULL && n < cap) {
		char exe[128];
		const enum cli_report_log_kind kind = cli_report_log_classify(e->d_name, exe, sizeof(exe));
		if (kind == CLI_REPORT_LOG_NONE) {
			continue;
		}
		struct cli_report_log *l = &logs[n];
		memset(l, 0, sizeof(*l));
		snprintf(l->path, sizeof(l->path), "%s/%s", dir, e->d_name);
		struct stat st;
		if (stat(l->path, &st) != 0 || !S_ISREG(st.st_mode)) {
			continue;
		}
		snprintf(l->name, sizeof(l->name), "%s", e->d_name);
		snprintf(l->exe, sizeof(l->exe), "%s", exe);
		l->kind = kind;
		l->size = (uint64_t)st.st_size;
		l->mtime = (int64_t)st.st_mtime;
		n++;
	}
	closedir(d);
	return n;
}

char *
cli_report_os_read_tail(const char *path, uint64_t max_bytes, size_t *out_len)
{
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		return NULL;
	}
	if (fseeko(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	const off_t size = ftello(f);
	const uint64_t want = (uint64_t)size < max_bytes ? (uint64_t)size : max_bytes;
	if (size < 0 || fseeko(f, size - (off_t)want, SEEK_SET) != 0) {
		fclose(f);
		return NULL;
	}
	char *buf = malloc((size_t)want + 1);
	if (buf == NULL) {
		fclose(f);
		return NULL;
	}
	const size_t got = fread(buf, 1, (size_t)want, f);
	fclose(f);
	buf[got] = '\0';
	if (out_len != NULL) {
		*out_len = got;
	}
	return buf;
}

FILE *
cli_report_os_temp_file(char *path, size_t cap)
{
	const char *dir = getenv("TMPDIR");
	snprintf(path, cap, "%s/displayxr-report-XXXXXX", dir != NULL && dir[0] != '\0' ? dir : "/tmp");
	const int fd = mkstemp(path);
	if (fd < 0) {
		return NULL;
	}
	FILE *f = fdopen(fd, "w+b");
	if (f == NULL) {
		close(fd);
		unlink(path);
	}
	return f;
}

FILE *
cli_report_os_fopen(const char *path, const char *mode)
{
	return fopen(path, mode);
}

void
cli_report_os_remove(const char *path)
{
	unlink(path);
}

#endif // _WIN32
