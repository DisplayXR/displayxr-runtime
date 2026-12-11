// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The clients' pre-connect failure log (`client_failures.jsonl`).
 * @ingroup aux_util
 */

#include "util/u_client_failure_log.h"

#include "xrt/xrt_config_os.h"
#include "os/os_time.h"
#include "util/u_status_snapshot.h"
#include "util/u_time.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef XRT_OS_WINDOWS
#include <windows.h>
#include <shlobj.h>
#else
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(_MSC_VER)
#define CFL_THREAD_LOCAL __declspec(thread)
#else
#define CFL_THREAD_LOCAL __thread
#endif

#define CFL_FILE_NAME "client_failures.jsonl"

//! This thread's pending cause ("" = none).
static CFL_THREAD_LOCAL char t_cause_code[32];
static CFL_THREAD_LOCAL char t_cause_text[XRT_STATUS_TEXT_MAX];


/*
 *
 * Cause.
 *
 */

void
u_client_failure_set_cause(const char *code, const char *text)
{
	(void)snprintf(t_cause_code, sizeof(t_cause_code), "%s", code != NULL ? code : "");
	(void)snprintf(t_cause_text, sizeof(t_cause_text), "%s", text != NULL ? text : "");
}

void
u_client_failure_clear_cause(void)
{
	t_cause_code[0] = '\0';
	t_cause_text[0] = '\0';
}


/*
 *
 * Paths.
 *
 */

#ifndef XRT_OS_WINDOWS
//! mkdir -p for a short absolute path (best effort).
static void
mkdir_p(const char *dir)
{
	char tmp[1024];
	if (snprintf(tmp, sizeof(tmp), "%s", dir) >= (int)sizeof(tmp)) {
		return;
	}
	for (char *p = tmp + 1; *p != '\0'; p++) {
		if (*p == '/') {
			*p = '\0';
			(void)mkdir(tmp, 0700);
			*p = '/';
		}
	}
	(void)mkdir(tmp, 0700);
}
#endif

//! The log directory for this user ("" = none).
static bool
log_dir(char *out, size_t cap)
{
	out[0] = '\0';
#if defined(XRT_OS_WINDOWS)
	char local[MAX_PATH];
	if (FAILED(SHGetFolderPathA(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, local))) {
		return false;
	}
	return snprintf(out, cap, "%s\\DisplayXR", local) < (int)cap;
#elif defined(XRT_OS_ANDROID)
	(void)cap;
	return false;
#else
	const char *home = getenv("HOME");
#if defined(XRT_OS_MACOS)
	if (home == NULL || home[0] == '\0') {
		return false;
	}
	return snprintf(out, cap, "%s/Library/Logs/DisplayXR", home) < (int)cap;
#else
	const char *xdg = getenv("XDG_STATE_HOME");
	if (xdg != NULL && xdg[0] == '/') {
		return snprintf(out, cap, "%s/displayxr", xdg) < (int)cap;
	}
	if (home == NULL || home[0] == '\0') {
		return false;
	}
	return snprintf(out, cap, "%s/.local/state/displayxr", home) < (int)cap;
#endif
#endif
}

bool
u_client_failure_log_path(char *out, size_t cap)
{
	if (out == NULL || cap == 0) {
		return false;
	}
	char dir[1024];
	if (!log_dir(dir, sizeof(dir))) {
		out[0] = '\0';
		return false;
	}
#ifdef XRT_OS_WINDOWS
	const int n = snprintf(out, cap, "%s\\" CFL_FILE_NAME, dir);
#else
	const int n = snprintf(out, cap, "%s/" CFL_FILE_NAME, dir);
#endif
	if (n < 0 || (size_t)n >= cap) {
		out[0] = '\0';
		return false;
	}
	return true;
}


/*
 *
 * Writer.
 *
 */

static long
file_size(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		return 0;
	}
	long n = 0;
	if (fseek(f, 0, SEEK_END) == 0) {
		n = ftell(f);
	}
	fclose(f);
	return n < 0 ? 0 : n;
}

bool
u_client_failure_append_to(const char *path, const struct xrt_status_failure *f, size_t max_bytes)
{
	if (path == NULL || path[0] == '\0' || f == NULL) {
		return false;
	}
	cJSON *o = u_status_failure_to_cjson(f);
	if (o == NULL) {
		return false;
	}
	char *line = cJSON_PrintUnformatted(o);
	cJSON_Delete(o);
	if (line == NULL) {
		return false;
	}
	const size_t len = strlen(line) + 1; // + '\n'

	if (max_bytes > 0 && (size_t)file_size(path) + len > max_bytes) {
		char old[1100];
		if (snprintf(old, sizeof(old), "%s.1", path) < (int)sizeof(old)) {
			(void)remove(old); // Windows rename() refuses an existing target
			(void)rename(path, old);
		}
	}

	bool ok = false;
	FILE *fp = fopen(path, "ab");
	if (fp != NULL) {
		ok = fprintf(fp, "%s\n", line) > 0;
		ok = fclose(fp) == 0 && ok;
	}
	cJSON_free(line);
	return ok;
}

//! This process's pid (os_process is not built on Android).
static int64_t
self_pid(void)
{
#ifdef XRT_OS_WINDOWS
	return (int64_t)GetCurrentProcessId();
#else
	return (int64_t)getpid();
#endif
}

//! This process's executable basename.
static void
self_exe(char *out, size_t cap)
{
	out[0] = '\0';
#if defined(XRT_OS_WINDOWS)
	char path[MAX_PATH];
	const DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
	if (n == 0 || n >= MAX_PATH) {
		return;
	}
	const char *base = strrchr(path, '\\');
	(void)snprintf(out, cap, "%s", base != NULL ? base + 1 : path);
#elif defined(XRT_OS_MACOS)
	const char *p = getprogname();
	(void)snprintf(out, cap, "%s", p != NULL ? p : "");
#elif defined(XRT_OS_LINUX)
	char path[1024];
	const ssize_t n = readlink("/proc/self/exe", path, sizeof(path) - 1);
	if (n <= 0) {
		return;
	}
	path[n] = '\0';
	const char *base = strrchr(path, '/');
	(void)snprintf(out, cap, "%s", base != NULL ? base + 1 : path);
#else
	(void)cap;
#endif
}

void
u_client_failure_record(const char *stage, const char *fallback_code, int32_t result, const char *text)
{
	struct xrt_status_failure f;
	memset(&f, 0, sizeof(f));
	f.time_unix_ms = os_realtime_get_ns() / (int64_t)U_TIME_1MS_IN_NS;
	f.pid = self_pid();
	f.result = result;
	self_exe(f.exe, sizeof(f.exe));
	(void)snprintf(f.stage, sizeof(f.stage), "%s", stage != NULL ? stage : "");
	const bool have_cause = t_cause_code[0] != '\0';
	(void)snprintf(f.code, sizeof(f.code), "%s",
	               have_cause ? t_cause_code : (fallback_code != NULL ? fallback_code : ""));
	(void)snprintf(f.text, sizeof(f.text), "%s",
	               have_cause && t_cause_text[0] != '\0' ? t_cause_text : (text != NULL ? text : ""));
	u_client_failure_clear_cause();

	char dir[1024];
	char path[1100];
	if (!log_dir(dir, sizeof(dir)) || !u_client_failure_log_path(path, sizeof(path))) {
		return;
	}
#ifdef XRT_OS_WINDOWS
	(void)CreateDirectoryA(dir, NULL); // the service normally made it already
	if (u_client_failure_append_to(path, &f, U_CLIENT_FAILURE_LOG_MAX_BYTES)) {
		return;
	}
	// A sandboxed process may not write there: its own %TEMP% at least keeps it on disk.
	char tmp[MAX_PATH];
	if (GetTempPathA(MAX_PATH, tmp) > 0 &&
	    snprintf(path, sizeof(path), "%s" CFL_FILE_NAME, tmp) < (int)sizeof(path)) {
		(void)u_client_failure_append_to(path, &f, U_CLIENT_FAILURE_LOG_MAX_BYTES);
	}
#else
	mkdir_p(dir);
	(void)u_client_failure_append_to(path, &f, U_CLIENT_FAILURE_LOG_MAX_BYTES);
#endif
}


/*
 *
 * Reader.
 *
 */

//! Parse every line of @p path into the ring @p ring (capacity @p max), oldest to newest.
static void
read_lines_into(const char *path, struct xrt_status_failure *ring, uint32_t max, uint32_t *count, uint32_t *head)
{
	FILE *fp = fopen(path, "rb");
	if (fp == NULL) {
		return;
	}
	char line[2048];
	while (fgets(line, sizeof(line), fp) != NULL) {
		const size_t n = strlen(line);
		if (n == sizeof(line) - 1 && line[n - 1] != '\n') {
			// An over-long line is not one of ours: drop the rest of it too.
			int c;
			while ((c = fgetc(fp)) != EOF && c != '\n') {
			}
			continue;
		}
		cJSON *o = cJSON_Parse(line);
		if (o == NULL) {
			continue;
		}
		struct xrt_status_failure f;
		const bool ok = u_status_failure_from_cjson(o, &f);
		cJSON_Delete(o);
		if (!ok) {
			continue;
		}
		ring[*head] = f;
		*head = (*head + 1) % max;
		if (*count < max) {
			(*count)++;
		}
	}
	fclose(fp);
}

uint32_t
u_client_failure_read_tail(const char *path, struct xrt_status_failure *out, uint32_t max)
{
	if (path == NULL || path[0] == '\0' || out == NULL || max == 0) {
		return 0;
	}
	struct xrt_status_failure *ring = calloc(max, sizeof(*ring));
	if (ring == NULL) {
		return 0;
	}
	uint32_t count = 0, head = 0;
	char old[1100];
	if (snprintf(old, sizeof(old), "%s.1", path) < (int)sizeof(old)) {
		read_lines_into(old, ring, max, &count, &head); // older lines first
	}
	read_lines_into(path, ring, max, &count, &head);
	// Newest first: walk back from the slot before head.
	for (uint32_t i = 0; i < count; i++) {
		out[i] = ring[(head + max - 1 - i) % max];
	}
	free(ring);
	return count;
}
