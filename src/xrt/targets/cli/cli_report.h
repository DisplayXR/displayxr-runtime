// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  `displayxr-cli report`: the pieces of the support report that do not
 *         need the runtime: redaction, the log manifest, the size budget, the
 *         zip writer, and the machine facts (OS, elevation, install markers).
 *
 * Two halves, like `cli_catalog`:
 *  - cli_report.c: pure code (redaction, budget, zip, log-name parsing). No
 *    operating-system calls, so tests/tests_cli_report.cpp covers it on every
 *    platform.
 *  - cli_report_os.c: the machine: the profile / user / host names to redact,
 *    the OS version, elevation, the registry install markers (Windows), and
 *    the log directories.
 *
 * The verb itself (cli_cmd_report.c) joins these to the existing verbs'
 * documents (`status`, `info`, `runtime status`, `catalog list`, `<class> list`).
 *
 * @ingroup targets_cli
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

struct cJSON;

/*
 *
 * Redaction.
 *
 */

#define CLI_REPORT_REDACT_MAX_PATHS 4
#define CLI_REPORT_REDACTED "<redacted>"

/*!
 * What to take out of every byte the report carries. Empty / NULL fields are
 * skipped. Matching is case-insensitive.
 */
struct cli_report_redact
{
	//! The user's profile directory (and its other spellings: an 8.3 short
	//! name, a symlink target), each replaced by `%USERPROFILE%`.
	const char *profile_paths[CLI_REPORT_REDACT_MAX_PATHS];
	//! The account name, replaced by `<user>` where it stands as a word.
	const char *user;
	//! The machine name, replaced by `<host>` where it stands as a word.
	const char *host;
};

/*!
 * Redact @p len bytes of @p in: the profile path (in its raw, JSON-escaped and
 * forward-slash forms) becomes `%USERPROFILE%`, the user `<user>`, the host
 * `<host>`, and the value after a secret-looking key (`token=`, `"password":`,
 * `licence_key=`, `Bearer `, ...) or a long base64/hex run after a bare `key=`
 * becomes `<redacted>`, as do bare well-known token shapes (JWTs, GitHub and
 * Slack tokens). Never breaks a JSON string: a replacement never consumes a
 * backslash or a quote. Returns a NUL-terminated `malloc`ed copy (the caller
 * `free()`s it) and its length in @p out_len (may be NULL); NULL on no memory.
 */
char *
cli_report_redact_text(const struct cli_report_redact *r, const char *in, size_t len, size_t *out_len);


/*
 *
 * Logs.
 *
 */

enum cli_report_log_kind
{
	CLI_REPORT_LOG_NONE = 0,    //!< not a runtime log
	CLI_REPORT_LOG_OTHER,       //!< an application using the runtime
	CLI_REPORT_LOG_SERVICE,     //!< displayxr-service
	CLI_REPORT_LOG_BROWSER,     //!< the DisplayXR Browser (chrome.exe)
	CLI_REPORT_LOG_SHELL,       //!< a workspace controller (displayxr-shell)
	CLI_REPORT_LOG_HOST_STDERR, //!< a satellite host's stdout / stderr (`DisplayXR_<host>.stderr.log[.1]`)
	CLI_REPORT_LOG_SELF,        //!< displayxr-cli itself: never reported
};

//! Short name of a kind, for the JSON ("service", "browser", "app", ...).
const char *
cli_report_log_kind_str(enum cli_report_log_kind k);

/*!
 * The kind of a runtime log by its file name: `DisplayXR_<exe>.<pid>_<stamp>.log`
 * (Windows u_file_logging.c, and the satellite hosts on every platform), a
 * satellite host's stdout / stderr file `DisplayXR_<host>.stderr.log` or its
 * rotated `DisplayXR_<host>.stderr.log.1` (CLI_REPORT_LOG_HOST_STDERR, #2975),
 * or a POSIX service log (`displayxr-service*.log`). Matching is
 * case-insensitive. @p exe gets the executable (or host) part when it parses.
 * CLI_REPORT_LOG_NONE for any other file.
 */
enum cli_report_log_kind
cli_report_log_classify(const char *file_name, char *exe, size_t exe_cap);

//! One log file found on disk.
struct cli_report_log
{
	char path[1024];
	char name[256];
	char exe[128];
	enum cli_report_log_kind kind;
	uint64_t size;
	int64_t mtime; //!< seconds since the Unix epoch, UTC
};

//! How many logs of each kind the report keeps, newest first.
#define CLI_REPORT_KEEP_SERVICE 2
#define CLI_REPORT_KEEP_BROWSER 3
#define CLI_REPORT_KEEP_SHELL 1
#define CLI_REPORT_KEEP_OTHER 4
//! Room for two providers' current file and its rotated `.1` (the earlier starts of a crash loop).
#define CLI_REPORT_KEEP_HOST_STDERR 4
#define CLI_REPORT_MAX_LOGS                                                                                            \
	(CLI_REPORT_KEEP_SERVICE + CLI_REPORT_KEEP_BROWSER + CLI_REPORT_KEEP_SHELL + CLI_REPORT_KEEP_OTHER +           \
	 CLI_REPORT_KEEP_HOST_STDERR)

/*!
 * Sort @p logs newest first, then keep at most CLI_REPORT_KEEP_<kind> of each
 * kind (and none of CLI_REPORT_LOG_SELF), still newest first. Returns the new
 * count; the kept entries are at the front of @p logs.
 */
int
cli_report_select_logs(struct cli_report_log *logs, int n);

/*!
 * The last @p max_lines lines of @p text (at most @p max_bytes of them, cut at
 * a line start when it can), as an offset into @p text. A trailing newline does
 * not count as an empty line.
 */
size_t
cli_report_tail_offset(const char *text, size_t len, int max_lines, size_t max_bytes);

/*!
 * The zip budget: @p n files of @p sizes, newest first, share @p budget bytes.
 * Each file gets all of its bytes while the budget lasts; the file that crosses
 * it keeps only its newest bytes (its tail: a log's oldest content is its
 * head), and every older one gets 0. @p keep[i] receives the bytes to keep.
 * Returns the total kept (never more than @p budget).
 */
uint64_t
cli_report_plan_budget(const uint64_t *sizes, int n, uint64_t budget, uint64_t *keep);

//! The total size of report.json plus the logs in a `--zip` (5 MB).
#define CLI_REPORT_ZIP_BUDGET (5u * 1024u * 1024u)

/*!
 * Of the zip budget, the part the satellite hosts' stdout / stderr files
 * (CLI_REPORT_LOG_HOST_STDERR) get first (#2975): they are small and say why a
 * conversion provider fell back or crashed, and newest-first alone lets one
 * busy service log take the whole budget before them. What they do not use
 * goes to the other logs.
 */
#define CLI_REPORT_ZIP_HOST_STDERR_BUDGET (512u * 1024u)

/*!
 * cli_report_plan_budget with a reserve: the entries with @p reserved[i] true
 * share min(@p reserve, @p budget) first (newest first among them), then the
 * others share what is left of @p budget. @p keep[i] receives the bytes to
 * keep. Returns the total kept (never more than @p budget).
 */
uint64_t
cli_report_plan_budget_reserved(
    const uint64_t *sizes, const bool *reserved, int n, uint64_t budget, uint64_t reserve, uint64_t *keep);
//! Lines of each log embedded in the JSON without `--zip`.
#define CLI_REPORT_TAIL_LINES 200
//! ... and at most this many bytes of them.
#define CLI_REPORT_TAIL_BYTES (64u * 1024u)


/*
 *
 * Zip (stored, no compression: no dependency, opens everywhere).
 *
 */

#define CLI_REPORT_ZIP_MAX_ENTRIES 64

struct cli_report_zip_entry
{
	char name[256];
	uint32_t crc;
	uint32_t size;
	uint32_t offset;
};

struct cli_report_zip
{
	FILE *f;
	uint16_t dos_time, dos_date;
	struct cli_report_zip_entry entries[CLI_REPORT_ZIP_MAX_ENTRIES];
	int count;
	uint32_t written; //!< bytes written so far: the next entry's offset
	bool failed;
};

//! CRC-32 (the zip polynomial) of @p len bytes, continuing from @p crc (start with 0).
uint32_t
cli_report_crc32(uint32_t crc, const void *data, size_t len);

//! Start a zip on @p f (opened "wb"), entries stamped with @p unix_time (local time is not used: UTC).
void
cli_report_zip_begin(struct cli_report_zip *z, FILE *f, int64_t unix_time);

//! Add one stored entry. False when the zip is full or a write failed.
bool
cli_report_zip_add(struct cli_report_zip *z, const char *name, const void *data, size_t len);

//! Write the central directory. False when any write failed. Does not close @p f.
bool
cli_report_zip_end(struct cli_report_zip *z);


/*
 *
 * The machine (cli_report_os.c).
 *
 */

//! The names redaction takes out, filled once per process.
struct cli_report_identity
{
	char profile[CLI_REPORT_REDACT_MAX_PATHS][1024];
	char user[256];
	char host[256];
};

void
cli_report_os_identity(struct cli_report_identity *id);

//! A redaction table pointing into @p id.
void
cli_report_redact_from_identity(struct cli_report_redact *r, const struct cli_report_identity *id);

/*!
 * `{ "name", "version", "build", "arch" }`: Windows' product name, display
 * version and build.UBR; uname() elsewhere.
 */
struct cJSON *
cli_report_os_describe(void);

//! True when this process runs elevated (Windows: an elevated token; POSIX: euid 0).
bool
cli_report_os_is_elevated(void);

/*!
 * The install markers (Windows): one object per component the installers
 * stamp in HKLM — `{ "id", "name", "version" | "absent", "source" }`, plus
 * any extra values worth reading (the browser's install path and runtime
 * floor). An empty array elsewhere.
 */
struct cJSON *
cli_report_os_install_markers(void);

/*!
 * The directories runtime logs are written to, for this platform, into @p dirs
 * (at most @p cap). Windows: `%LOCALAPPDATA%\DisplayXR` and `%TEMP%` (the
 * fallback of sandboxed processes). macOS: `~/Library/Logs/DisplayXR` (the
 * satellite hosts) and `/tmp` (the service LaunchAgent). Linux:
 * `$XDG_STATE_HOME/displayxr` and `/tmp`. Returns the count.
 */
int
cli_report_os_log_dirs(char dirs[][1024], int cap);

/*!
 * Append to @p logs (at most @p cap in total, starting at @p n) every runtime
 * log in @p dir that @ref cli_report_log_classify recognises. Returns the new count.
 */
int
cli_report_os_scan_logs(const char *dir, struct cli_report_log *logs, int n, int cap);

/*!
 * Read the last @p max_bytes bytes of @p path (all of it when smaller) into a
 * `malloc`ed NUL-terminated buffer; @p out_len its length. NULL when unreadable.
 * Opens shared, so a log a process is still writing can be read.
 */
char *
cli_report_os_read_tail(const char *path, uint64_t max_bytes, size_t *out_len);

/*!
 * A temporary file this process can write and read back (opened "w+b") and its
 * path, which the caller removes. NULL on failure.
 */
FILE *
cli_report_os_temp_file(char *path, size_t cap);

//! fopen() of a UTF-8 path (Windows: through _wfopen, so any user name works).
FILE *
cli_report_os_fopen(const char *path, const char *mode);

//! Delete a file by its UTF-8 path.
void
cli_report_os_remove(const char *path);

//! Seconds since the Unix epoch, UTC, as ISO 8601 ("2026-12-04T10:11:12Z").
void
cli_report_iso8601(int64_t t, char *out, size_t cap);

#ifdef __cplusplus
}
#endif
