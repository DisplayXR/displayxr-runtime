// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  `displayxr-cli report [--json] [--zip <path>]`: one support report.
 *
 * One JSON document with everything a support request needs, built in this
 * process from the verbs that already answer each part (none of them is run
 * as a child):
 *
 *   reporter        this CLI's version and git tag, the OS and its build, the
 *                   time (UTC), whether the process is elevated;
 *   status          the `status --json` document, plus `status_fetch`: whether
 *                   the service was reached and, if not, why;
 *   info            the `info --json` document (GPU adapters with their driver
 *                   versions included);
 *   runtime_status  the `runtime status --json` document (the OpenXR
 *                   ActiveRuntime chain);
 *   components      the installers' version markers (the Leia SR platform and
 *                   the DisplayXR Browser named out), and `catalog list
 *                   --installed --json`;
 *   providers       `dp|input|conv|tracking list --json` (versions, licence);
 *   logs            the newest runtime logs: path, size, time; without --zip,
 *                   the last lines of each.
 *
 * `--zip <path>` writes report.json and the logs themselves into a zip, newest
 * first, at most CLI_REPORT_ZIP_BUDGET in all: the log that crosses the budget
 * keeps its newest bytes, older ones are listed but left out.
 *
 * Everything that leaves this process — the JSON, the log tails, the zipped
 * logs — is redacted first (cli_report_redact_text): the profile path, the
 * user and machine names, and anything that looks like a key or a token.
 *
 * The order matters: each part that loads the plug-ins (the headless status,
 * the provider lists, info) comes after the parts that do not, and info's
 * handles are torn down only once the report is written (#1892: a plug-in's
 * worker thread may end the process during teardown).
 *
 * @ingroup targets_cli
 */

#include "cli_common.h"
#include "cli_catalog.h"
#include "cli_query.h"
#include "cli_report.h"

#include "util/u_git_tag.h"

#include <cjson/cJSON.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <io.h>
#define rep_dup _dup
#define rep_dup2 _dup2
#define rep_close _close
#define rep_fileno _fileno
#else
#include <unistd.h>
#define rep_dup dup
#define rep_dup2 dup2
#define rep_close close
#define rep_fileno fileno
#endif

#define MAX_FOUND_LOGS 512
#define MAX_LOG_DIRS 4


/*
 *
 * Running a verb in this process, its stdout collected.
 *
 */

typedef int (*verb_fn)(int argc, const char **argv);

//! Read the whole of @p f (from its start) into a malloc'd NUL-terminated string.
static char *
slurp(FILE *f, size_t *out_len)
{
	if (fflush(f) != 0 || fseek(f, 0, SEEK_END) != 0) {
		return NULL;
	}
	const long n = ftell(f);
	if (n < 0 || fseek(f, 0, SEEK_SET) != 0) {
		return NULL;
	}
	char *buf = malloc((size_t)n + 1);
	if (buf == NULL) {
		return NULL;
	}
	const size_t got = fread(buf, 1, (size_t)n, f);
	buf[got] = '\0';
	if (out_len != NULL) {
		*out_len = got;
	}
	return buf;
}

/*!
 * Run @p fn with its stdout pointed at a temporary file, and return what it
 * printed. stderr is untouched (a verb's notes still reach the caller's).
 */
static char *
capture_verb(verb_fn fn, int argc, const char **argv, int *out_rc)
{
	char path[1024];
	FILE *tmp = cli_report_os_temp_file(path, sizeof(path));
	if (tmp == NULL) {
		return NULL;
	}
	fflush(stdout);
	const int saved = rep_dup(rep_fileno(stdout));
	if (saved < 0 || rep_dup2(rep_fileno(tmp), rep_fileno(stdout)) < 0) {
		if (saved >= 0) {
			rep_close(saved);
		}
		fclose(tmp);
		cli_report_os_remove(path);
		return NULL;
	}
	*out_rc = fn(argc, argv);
	fflush(stdout);
	rep_dup2(saved, rep_fileno(stdout));
	rep_close(saved);
	char *text = slurp(tmp, NULL);
	fclose(tmp);
	cli_report_os_remove(path);
	return text;
}

/*!
 * The JSON document in a verb's output: from the first '{' to the last '}',
 * so a log line printed around it cannot break the parse (the Dashboard and
 * the CI gate extract it the same way). `{ "exit_code", "document" }`, or
 * `"raw"` + `"error"` when there is none.
 */
static cJSON *
verb_result(const char *text, int rc)
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddNumberToObject(o, "exit_code", rc);
	if (text == NULL) {
		cJSON_AddStringToObject(o, "error", "could not collect the output");
		return o;
	}
	const char *a = strchr(text, '{');
	const char *b = strrchr(text, '}');
	cJSON *doc = (a != NULL && b != NULL && b > a) ? cJSON_ParseWithLength(a, (size_t)(b - a + 1)) : NULL;
	if (doc != NULL) {
		cJSON_AddItemToObject(o, "document", doc);
	} else {
		cJSON_AddStringToObject(o, "error", "the output is not a JSON document");
		cJSON_AddStringToObject(o, "raw", text);
	}
	return o;
}

static cJSON *
run_verb(verb_fn fn, int argc, const char **argv)
{
	int rc = -1;
	char *text = capture_verb(fn, argc, argv, &rc);
	cJSON *o = verb_result(text, rc);
	free(text);
	return o;
}


/*
 *
 * The parts.
 *
 */

static cJSON *
reporter_json(int64_t now)
{
	cJSON *o = cJSON_CreateObject();
	cJSON *cli = cJSON_AddObjectToObject(o, "cli");
	char v[48];
	snprintf(v, sizeof(v), "%u.%u.%u", (unsigned)u_version_major, (unsigned)u_version_minor,
	         (unsigned)u_version_patch);
	cJSON_AddStringToObject(cli, "version", v);
	cJSON_AddStringToObject(cli, "git_tag", u_git_tag);
	cJSON_AddItemToObject(o, "os", cli_report_os_describe());
	char iso[32];
	cli_report_iso8601(now, iso, sizeof(iso));
	cJSON_AddStringToObject(o, "time_utc", iso);
	cJSON_AddBoolToObject(o, "elevated", cli_report_os_is_elevated());
	return o;
}

static cJSON *
find_marker(cJSON *markers, const char *id)
{
	cJSON *m;
	cJSON_ArrayForEach(m, markers)
	{
		const cJSON *mid = cJSON_GetObjectItemCaseSensitive(m, "id");
		if (cJSON_IsString(mid) && strcmp(mid->valuestring, id) == 0) {
			return m;
		}
	}
	return NULL;
}

static cJSON *
components_json(void)
{
	cJSON *o = cJSON_CreateObject();
	cJSON *markers = cli_report_os_install_markers();
	// The two a support request asks about first, named out of the list.
	static const char *const named[] = {"leiasr_runtime", "browser"};
	for (size_t i = 0; i < sizeof(named) / sizeof(named[0]); i++) {
		cJSON *m = find_marker(markers, named[i]);
		if (m != NULL) {
			cJSON_AddItemToObject(o, named[i], cJSON_Duplicate(m, true));
		} else {
			cJSON *a = cJSON_AddObjectToObject(o, named[i]);
			cJSON_AddBoolToObject(a, "present", false);
			cJSON_AddStringToObject(a, "version", "absent");
			cJSON_AddStringToObject(a, "source", "not read on this platform (Windows registry)");
		}
	}
	cJSON_AddItemToObject(o, "markers", markers);

	// `catalog list --installed --json`: the install engine's view, offline.
	char path[1024];
	FILE *tmp = cli_report_os_temp_file(path, sizeof(path));
	cJSON *cat = NULL;
	if (tmp != NULL) {
		const char *args[] = {"displayxr-cli", "catalog", "list", "--installed", "--json"};
		const int rc = cli_catalog_run_to(tmp, 5, args);
		char *text = slurp(tmp, NULL);
		fclose(tmp);
		cli_report_os_remove(path);
		cat = verb_result(text, rc);
		cJSON_AddStringToObject(cat, "message", cli_catalog_exit_message(rc));
		free(text);
	} else {
		cat = cJSON_CreateObject();
		cJSON_AddStringToObject(cat, "error", "no temporary file");
	}
	cJSON_AddItemToObject(o, "catalog", cat);
	return o;
}

static cJSON *
providers_json(void)
{
	cJSON *o = cJSON_CreateObject();
	const char *dp[] = {"displayxr-cli", "dp", "list", "--json"};
	cJSON_AddItemToObject(o, "display_processors", run_verb(cli_cmd_dp, 4, dp));
	const char *in[] = {"displayxr-cli", "input", "list", "--json"};
	cJSON_AddItemToObject(o, "input", run_verb(cli_cmd_input, 4, in));
	const char *cv[] = {"displayxr-cli", "conv", "list", "--json"};
	cJSON_AddItemToObject(o, "conversion", run_verb(cli_cmd_conv, 4, cv));
	const char *tr[] = {"displayxr-cli", "tracking", "list", "--json"};
	cJSON_AddItemToObject(o, "tracking", run_verb(cli_cmd_tracking, 4, tr));
	return o;
}

//! Every runtime log on this machine, newest first, CLI_REPORT_KEEP_* of each kind.
static int
find_logs(struct cli_report_log *logs, cJSON *dirs_json)
{
	char dirs[MAX_LOG_DIRS][1024];
	const int nd = cli_report_os_log_dirs(dirs, MAX_LOG_DIRS);
	int n = 0;
	for (int d = 0; d < nd; d++) {
		cJSON_AddItemToArray(dirs_json, cJSON_CreateString(dirs[d]));
		n = cli_report_os_scan_logs(dirs[d], logs, n, MAX_FOUND_LOGS);
	}
	return n;
}

static cJSON *
log_entry_json(const struct cli_report_log *l)
{
	cJSON *o = cJSON_CreateObject();
	cJSON_AddStringToObject(o, "path", l->path);
	cJSON_AddStringToObject(o, "name", l->name);
	cJSON_AddStringToObject(o, "kind", cli_report_log_kind_str(l->kind));
	cJSON_AddStringToObject(o, "exe", l->exe);
	cJSON_AddNumberToObject(o, "size", (double)l->size);
	char iso[32];
	cli_report_iso8601(l->mtime, iso, sizeof(iso));
	cJSON_AddStringToObject(o, "mtime_utc", iso);
	return o;
}

//! The last CLI_REPORT_TAIL_LINES lines of a log, redacted.
static void
add_tail(cJSON *entry, const struct cli_report_log *l, const struct cli_report_redact *red)
{
	size_t n = 0;
	char *raw = cli_report_os_read_tail(l->path, (uint64_t)CLI_REPORT_TAIL_BYTES * 4, &n);
	if (raw == NULL) {
		cJSON_AddNullToObject(entry, "tail");
		cJSON_AddStringToObject(entry, "tail_error", "unreadable");
		return;
	}
	size_t rn = 0;
	char *r = cli_report_redact_text(red, raw, n, &rn);
	free(raw);
	if (r == NULL) {
		cJSON_AddNullToObject(entry, "tail");
		return;
	}
	const size_t off = cli_report_tail_offset(r, rn, CLI_REPORT_TAIL_LINES, CLI_REPORT_TAIL_BYTES);
	cJSON_AddStringToObject(entry, "tail", r + off);
	free(r);
}


/*
 *
 * The zip.
 *
 */

struct zip_log
{
	char *text; //!< redacted, the newest bytes that fit
	size_t len;
	size_t dropped; //!< redacted bytes left out (the oldest)
};

/*!
 * Read and redact the logs newest first until @p budget redacted bytes are in
 * hand, the host stderr files first from their own share
 * (CLI_REPORT_ZIP_HOST_STDERR_BUDGET), then plan the budget over them
 * (cli_report_plan_budget_reserved) and cut each at a line start. Older logs
 * past the budget are not read at all.
 */
static void
zip_collect(
    const struct cli_report_log *logs, int n, uint64_t budget, const struct cli_report_redact *red, struct zip_log *out)
{
	uint64_t sizes[CLI_REPORT_MAX_LOGS] = {0};
	uint64_t keep[CLI_REPORT_MAX_LOGS] = {0};
	bool reserved[CLI_REPORT_MAX_LOGS] = {0};
	for (int i = 0; i < n; i++) {
		memset(&out[i], 0, sizeof(out[i]));
		reserved[i] = logs[i].kind == CLI_REPORT_LOG_HOST_STDERR;
	}
	// The host stderr files first, from their own share (#2975), then the rest.
	const uint64_t reserve =
	    CLI_REPORT_ZIP_HOST_STDERR_BUDGET < budget ? CLI_REPORT_ZIP_HOST_STDERR_BUDGET : budget;
	uint64_t have_reserved = 0;
	uint64_t have = 0;
	for (int pass = 0; pass < 2; pass++) {
		const uint64_t used = have_reserved < reserve ? have_reserved : reserve;
		const uint64_t limit = pass == 0 ? reserve : budget - used;
		uint64_t *got = pass == 0 ? &have_reserved : &have;
		for (int i = 0; i < n; i++) {
			if (reserved[i] != (pass == 0) || *got >= limit) {
				continue;
			}
			size_t rn = 0;
			char *raw = cli_report_os_read_tail(logs[i].path, limit - *got + 4096, &rn);
			if (raw == NULL) {
				continue;
			}
			size_t len = 0;
			out[i].text = cli_report_redact_text(red, raw, rn, &len);
			free(raw);
			out[i].len = out[i].text != NULL ? len : 0;
			// What was not even read counts as dropped too.
			out[i].dropped = logs[i].size > rn ? (size_t)(logs[i].size - rn) : 0;
			sizes[i] = out[i].len;
			*got += out[i].len;
		}
	}
	cli_report_plan_budget_reserved(sizes, reserved, n, budget, reserve, keep);
	for (int i = 0; i < n; i++) {
		if (out[i].text == NULL || keep[i] >= out[i].len) {
			continue;
		}
		size_t off = out[i].len - (size_t)keep[i];
		// Start at a line: drop the partial one.
		while (off < out[i].len && out[i].text[off - 1] != '\n') {
			off++;
		}
		out[i].dropped += off;
		memmove(out[i].text, out[i].text + off, out[i].len - off);
		out[i].len -= off;
		out[i].text[out[i].len] = '\0';
	}
}

static char *
redacted_json(cJSON *root, const struct cli_report_redact *red, size_t *out_len)
{
	char *text = cJSON_Print(root);
	if (text == NULL) {
		return NULL;
	}
	char *r = cli_report_redact_text(red, text, strlen(text), out_len);
	cJSON_free(text);
	return r;
}

static int
write_zip(const char *path,
          cJSON *root,
          cJSON *log_entries,
          const struct cli_report_log *logs,
          int nlogs,
          const struct cli_report_redact *red,
          int64_t now,
          bool json)
{
	// Measure report.json first (its zip section included), then give the logs the rest.
	const size_t reserve = 8 * 1024;
	size_t jlen = 0;
	char *probe = redacted_json(root, red, &jlen);
	free(probe);
	const uint64_t budget = CLI_REPORT_ZIP_BUDGET > jlen + reserve ? CLI_REPORT_ZIP_BUDGET - jlen - reserve : 0;

	struct zip_log zl[CLI_REPORT_MAX_LOGS];
	zip_collect(logs, nlogs, budget, red, zl);

	cJSON *zinfo = cJSON_AddObjectToObject(root, "zip");
	cJSON_AddNumberToObject(zinfo, "budget_bytes", (double)CLI_REPORT_ZIP_BUDGET);
	uint64_t total_logs = 0;
	for (int i = 0; i < nlogs; i++) {
		cJSON *e = cJSON_GetArrayItem(log_entries, i);
		char name[300];
		snprintf(name, sizeof(name), "logs/%s", logs[i].name);
		cJSON_AddStringToObject(e, "zip_entry", zl[i].len > 0 ? name : "");
		cJSON_AddNumberToObject(e, "included_bytes", (double)zl[i].len);
		cJSON_AddBoolToObject(e, "truncated", zl[i].dropped > 0);
		total_logs += zl[i].len;
	}
	cJSON_AddNumberToObject(zinfo, "log_bytes", (double)total_logs);

	size_t rlen = 0;
	char *report = redacted_json(root, red, &rlen);
	FILE *f = cli_report_os_fopen(path, "wb");
	bool ok = report != NULL && f != NULL;
	if (ok) {
		struct cli_report_zip z;
		cli_report_zip_begin(&z, f, now);
		ok = cli_report_zip_add(&z, "report.json", report, rlen);
		for (int i = 0; ok && i < nlogs; i++) {
			if (zl[i].len == 0) {
				continue;
			}
			char name[300];
			snprintf(name, sizeof(name), "logs/%s", logs[i].name);
			ok = cli_report_zip_add(&z, name, zl[i].text, zl[i].len);
		}
		ok = cli_report_zip_end(&z) && ok;
	}
	if (f != NULL && fclose(f) != 0) {
		ok = false;
	}
	for (int i = 0; i < nlogs; i++) {
		free(zl[i].text);
	}

	if (json) {
		cJSON *res = cJSON_CreateObject();
		cJSON_AddBoolToObject(res, "ok", ok);
		cJSON_AddStringToObject(res, "zip", path);
		cJSON_AddNumberToObject(res, "report_bytes", (double)rlen);
		cJSON_AddNumberToObject(res, "log_bytes", (double)total_logs);
		cJSON_AddNumberToObject(res, "logs", (double)nlogs);
		if (!ok) {
			cJSON_AddStringToObject(res, "error",
			                        f == NULL ? "could not create the zip file" : "write failed");
		}
		char *t = redacted_json(res, red, NULL);
		if (t != NULL) {
			printf("%s\n", t);
			free(t);
		}
		cJSON_Delete(res);
	} else if (ok) {
		printf("Wrote %s: report.json (%zu bytes) + %d log(s), %llu bytes of logs.\n", path, rlen, nlogs,
		       (unsigned long long)total_logs);
	} else {
		fprintf(stderr, "displayxr-cli report: could not write %s\n", path);
	}
	free(report);
	fflush(stdout);
	return ok ? 0 : 1;
}


/*
 *
 * The verb.
 *
 */

static void
print_usage(void)
{
	fprintf(stderr,
	        "Usage: displayxr-cli report [--json] [--zip <path>]\n"
	        "  One support report: runtime and OS versions, the status snapshot, info, the\n"
	        "  OpenXR ActiveRuntime chain, installed components, providers and the newest logs.\n"
	        "  Prints JSON (log tails embedded). --zip <path> writes report.json plus the logs\n"
	        "  (newest first, 5 MB in all) to a zip instead. Paths, user and machine names and\n"
	        "  anything that looks like a key or token are redacted.\n");
}

int
cli_cmd_report(int argc, const char **argv)
{
	const bool json = cli_has_flag(argc, argv, "--json");
	// Windows: the arguments as UTF-8 (a zip path with any character in it).
	const char **u8 = cli_catalog_os_utf8_args(argc);
	const char **args = u8 != NULL ? u8 : argv;
	const char *zip = NULL;
	for (int i = 2; i < argc; i++) {
		if (strcmp(args[i], "--zip") == 0) {
			if (i + 1 >= argc) {
				print_usage();
				return 2;
			}
			zip = args[++i];
		} else if (strcmp(args[i], "--json") != 0) {
			print_usage();
			return 2;
		}
	}

	struct cli_report_identity id;
	cli_report_os_identity(&id);
	struct cli_report_redact red;
	cli_report_redact_from_identity(&red, &id);
	const int64_t now = (int64_t)time(NULL);

	cJSON *root = cJSON_CreateObject();
	cJSON_AddStringToObject(root, "report", "displayxr-support-report");
	cJSON_AddNumberToObject(root, "schema", 1);
	cJSON_AddItemToObject(root, "reporter", reporter_json(now));
	cJSON *rd = cJSON_AddObjectToObject(root, "redaction");
	cJSON_AddStringToObject(rd, "profile", "%USERPROFILE%");
	cJSON_AddStringToObject(rd, "user", "<user>");
	cJSON_AddStringToObject(rd, "host", "<host>");
	cJSON_AddStringToObject(rd, "secrets", CLI_REPORT_REDACTED);

	// No plug-in is loaded for these.
	cJSON_AddItemToObject(root, "runtime_status", cli_runtime_status_json());
	cJSON_AddItemToObject(root, "components", components_json());

	struct cli_report_log *logs = calloc(MAX_FOUND_LOGS, sizeof(*logs));
	cJSON *logs_json = cJSON_AddObjectToObject(root, "logs");
	cJSON *dirs = cJSON_AddArrayToObject(logs_json, "dirs");
	int nlogs = 0;
	if (logs != NULL) {
		const int found = find_logs(logs, dirs);
		cJSON_AddNumberToObject(logs_json, "found", found);
		nlogs = cli_report_select_logs(logs, found);
	}
	cJSON *files = cJSON_AddArrayToObject(logs_json, "files");
	for (int i = 0; i < nlogs; i++) {
		cJSON_AddItemToArray(files, log_entry_json(&logs[i]));
	}

	// These load the plug-ins (headless) when the service is not reached.
	cJSON *fetch = NULL;
	cJSON *status = cli_status_report_json(&fetch);
	cJSON_AddItemToObject(root, "status_fetch", fetch);
	cJSON_AddItemToObject(root, "status", status != NULL ? status : cJSON_CreateNull());
	// A wedged service (status == NULL) still holds the plug-in: loading it
	// here headless could hang the same way, so the plug-in parts are skipped.
	const bool load_plugins = status != NULL;
	if (load_plugins) {
		cJSON_AddItemToObject(root, "providers", providers_json());
	} else {
		cJSON_AddStringToObject(root, "providers", "skipped: the service is wedged");
		cJSON_AddStringToObject(root, "info", "skipped: the service is wedged");
	}

	// info last: its handles stay open until the report is out (#1892).
	struct cli_query_result *r = load_plugins ? calloc(1, sizeof(*r)) : NULL;
	struct cli_query_handles h;
	memset(&h, 0, sizeof(h));
	if (r != NULL) {
		cli_query_fill(r, &h, NULL);
		cli_query_lift_caps_from_service(r);
		cJSON *info = cli_query_info_to_cjson(r);
		cli_camera_calibration_annotate_info(info);
		cJSON_AddItemToObject(root, "info", info);
	}

	int rc = 0;
	if (zip != NULL) {
		rc = write_zip(zip, root, files, logs, nlogs, &red, now, json);
	} else {
		for (int i = 0; i < nlogs; i++) {
			add_tail(cJSON_GetArrayItem(files, i), &logs[i], &red);
		}
		size_t n = 0;
		char *text = redacted_json(root, &red, &n);
		if (text != NULL) {
			fwrite(text, 1, n, stdout);
			fputc('\n', stdout);
			free(text);
		} else {
			rc = 1;
		}
		fflush(stdout);
	}
	fflush(stderr);

	cJSON_Delete(root);
	free(logs);
	if (r != NULL) {
		cli_query_teardown(&h);
		free(r);
	}
	return rc;
}
