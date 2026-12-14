// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get: plan / fetch / install / uninstall DisplayXR components
 *         from the signed component catalog. Epic #2702 (P1 #2704, P2 #2705);
 *         ADR-064 steps 2 and 3 (schema 2, receipts, uninstall, inventory).
 *
 * This file is the order of work, the same on every platform: the verbs,
 * loading and checking the catalog, fetching and verifying every asset before
 * any installer runs, the receipts. What to do is decided in get_core.c,
 * which has no OS calls and is unit-tested (tests/tests_get_catalog.cpp);
 * what the machine does is get_os.h's (get_os_win.c, get_os_posix.c).
 *
 * Rules that matter more than the code (docs/specs/runtime/dxr-get.md):
 * - Fail closed: a payload installs only if its size, SHA-256 and signer
 *   (Authenticode on Windows, the detached Ed25519 signature on Linux) all
 *   match the signed catalog, and the signer is one the catalog delegates to
 *   the item's own publisher.
 * - Every installable binary is signed. There is no hash-pinned-only form.
 * - A stale or unreachable catalog is "offline", never an authority: it can
 *   only ever cause dxr-get to do nothing.
 * - Never downgrade, never touch ActiveRuntime, never write Trust\Allowlist.
 * - A hardware item installs only on positive evidence (a high-confidence
 *   catalog detect rule matching this machine).
 * - No unbounded wait: every network call has a timeout and a retry limit,
 *   and a child installer is waited for a bounded time.
 */

#include "get.h"
#include "get_core.h"
#include "get_log_channel.h"
#include "get_os.h"
#include "get_terms_text.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CATALOG_V2 "https://updates.displayxr.org/catalog/v2/stable.json"
#define CATALOG_V1 "https://updates.displayxr.org/catalog/v1/stable.json"
#define MAX_RECEIPTS 128

//! How long an uninstaller that returned at once (NSIS re-executes itself from
//! %TEMP%) is given to actually remove the component.
#define UNINSTALL_SETTLE_MS (120u * 1000u)

//! `--log-pipe <token>`: every message also goes to the front end's pipe (get_log_channel.h).
static dxr_log_channel_t g_log_channel = DXR_LOG_CHANNEL_NONE;

void
dxr_log(const char *fmt, ...)
{
	// One buffer for both destinations. What is logged can hold text that came
	// from the command line, the registry or a catalog: control characters are
	// taken out, so that neither a terminal nor a front end reading the channel
	// line by line can be told something dxr-get did not say.
	char line[8192]; // the usage text is the longest message
	va_list ap;
	va_start(ap, fmt);
	int n = vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);
	if (n <= 0) {
		return;
	}
	if (n >= (int)sizeof(line)) {
		n = (int)sizeof(line) - 1;
		line[n - 1] = '\n'; // a cut message still ends its line
	}
	dxr_log_sanitize(line);
	if (g_log_channel != DXR_LOG_CHANNEL_NONE && !dxr_log_channel_write(g_log_channel, line, (size_t)n)) {
		// The front end is gone or not reading. One bounded wait was spent; no more.
		dxr_log_channel_close(g_log_channel);
		g_log_channel = DXR_LOG_CHANNEL_NONE;
	}
	(void)fputs(line, stderr);
	(void)fflush(stderr);
}

static bool
env_on(const char *name)
{
	const char *v = getenv(name);
	return v != NULL && strcmp(v, "1") == 0;
}

static const char *
jstr(const cJSON *o, const char *k)
{
	const cJSON *v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
	return cJSON_IsString(v) ? v->valuestring : NULL;
}

static void
print_json(cJSON *o)
{
	char *s = cJSON_PrintUnformatted(o);
	printf("%s\n", s);
	(void)fflush(stdout);
	cJSON_free(s);
	cJSON_Delete(o);
}

static bool
is_admin(void)
{
	return dxr_os_is_admin();
}

//! ASCII case-insensitive equality (a hex digest written in either case).
static bool
ascii_ieq(const char *a, const char *b)
{
	for (; *a != '\0' && *b != '\0'; a++, b++) {
		char x = *a, y = *b;
		if (x >= 'A' && x <= 'Z') {
			x = (char)(x - 'A' + 'a');
		}
		if (y >= 'A' && y <= 'Z') {
			y = (char)(y - 'A' + 'a');
		}
		if (x != y) {
			return false;
		}
	}
	return *a == *b;
}

//! ASCII case-insensitive prefix test.
static bool
ascii_iprefix(const char *s, const char *prefix)
{
	for (; *prefix != '\0'; s++, prefix++) {
		char x = *s, y = *prefix;
		if (x >= 'A' && x <= 'Z') {
			x = (char)(x - 'A' + 'a');
		}
		if (y >= 'A' && y <= 'Z') {
			y = (char)(y - 'A' + 'a');
		}
		if (x == '\0' || x != y) {
			return false;
		}
	}
	return true;
}

/*
 * Detect evidence, gathered once per run (#2737): `list` evaluates every item's
 * rules, and a SetupAPI walk per rule set would be wasted work.
 */
#define MAX_EDIDS DXR_MAX_EDIDS
#define MAX_USB DXR_MAX_USB

static struct
{
	struct dxr_edid_id edid[MAX_EDIDS];
	int n_edid; //!< -1 until gathered
	struct dxr_usb_id usb[MAX_USB];
	int n_usb; //!< -1 until gathered
} g_evidence = {.n_edid = -1, .n_usb = -1};

static int
env_edids(void *u, struct dxr_edid_id *out, int max)
{
	(void)u;
	if (g_evidence.n_edid < 0) {
		g_evidence.n_edid = dxr_detect_edids(g_evidence.edid, MAX_EDIDS);
	}
	int n = g_evidence.n_edid < max ? g_evidence.n_edid : max;
	memcpy(out, g_evidence.edid, (size_t)n * sizeof(*out));
	return n;
}

static int
env_usb(void *u, struct dxr_usb_id *out, int max)
{
	(void)u;
	if (g_evidence.n_usb < 0) {
		g_evidence.n_usb = dxr_detect_usb(g_evidence.usb, MAX_USB);
	}
	int n = g_evidence.n_usb < max ? g_evidence.n_usb : max;
	memcpy(out, g_evidence.usb, (size_t)n * sizeof(*out));
	return n;
}

static bool
env_receipt(void *u, const char *id, struct dxr_receipt *out)
{
	(void)u;
	return dxr_os_receipt_read(id, out);
}

static uint64_t
env_cached_bytes(void *u, const char *sha, const char *file, uint64_t size)
{
	(void)u;
	dxr_pchar dir[DXR_PATH_MAX], path[DXR_PATH_MAX + 8];
	if (!dxr_os_downloads_dir(dir, DXR_PATH_MAX, false)) {
		return 0;
	}
	dxr_os_asset_path(path, DXR_PATH_MAX, dir, sha, file, "");
	if (dxr_os_path_exists(path)) {
		return size; // a finished file is named by its hash; it is re-hashed before use
	}
	dxr_os_asset_path(path, DXR_PATH_MAX + 8, dir, sha, file, ".part");
	uint64_t got = dxr_os_file_size(path);
	return got > size ? 0 : got;
}

/*!
 * Not const: --assume-runtime / --assume-abi fill in the tail of it, and the
 * platform fills in how it reads the machine (dxr_os_env_init, in dxr_main).
 */
static struct dxr_env k_env = {
    .edids = env_edids,
    .usb = env_usb,
    .receipt = env_receipt,
    .cached_bytes = env_cached_bytes,
};

/*
 * Catalog.
 */

/*!
 * Fetches, verifies and parses one catalog document (schema 1 or 2).
 * @p no_network is set when the failure was a transport error: the host could
 * not be reached at all, so asking it for another document is pointless.
 */
static int
load_catalog(const char *where, bool verify, struct dxr_catalog *c, bool *no_network)
{
	memset(c, 0, sizeof(*c));
	*no_network = false;
	char *body = NULL, *sig = NULL;
	size_t blen = 0, slen = 0;
	char sig_where[2100];
	(void)snprintf(sig_where, sizeof(sig_where), "%s.sig", where);
	const bool remote = ascii_iprefix(where, "https://") || ascii_iprefix(where, "http://");
	dxr_log("catalog: %s\n", where);
	if (remote) {
		int st = dxr_http_get_mem(where, &body, &blen, 4 * 1024 * 1024);
		if (st != 200) {
			dxr_log("catalog unavailable (%s %d) -- treating as offline\n",
			        st < 0 ? "network error" : "HTTP", st);
			*no_network = st < 0;
			return DXR_GET_OFFLINE;
		}
		if (verify && dxr_http_get_mem(sig_where, &sig, &slen, 4096) != 200) {
			free(body);
			dxr_log("catalog signature unavailable -- treating as offline\n");
			return DXR_GET_OFFLINE;
		}
	} else {
		if (!dxr_os_read_whole_file(where, &body, &blen)) {
			dxr_log("cannot read catalog file %s\n", where);
			return DXR_GET_OFFLINE;
		}
		if (verify && !dxr_os_read_whole_file(sig_where, &sig, &slen)) {
			free(body);
			dxr_log("cannot read catalog signature %s\n", sig_where);
			return DXR_GET_OFFLINE;
		}
	}
	char key_id[16];
	if (verify) {
		// The root of trust for both schemas: the catalog keys compiled into
		// this build. Everything else a schema-2 catalog says (publishers,
		// their signers) is trusted because this signature covers it.
		bool ok = dxr_catalog_signature_ok(body, blen, sig, key_id);
		free(sig);
		if (!ok) {
			free(body);
			dxr_log("catalog signature INVALID -- refusing it\n");
			return DXR_GET_BAD_SIGNATURE;
		}
	} else {
		(void)snprintf(key_id, sizeof(key_id), "UNVERIFIED");
		dxr_log("WARNING: catalog signature NOT verified (DXR_GET_DEV, test-root-key build)\n");
	}
	char err[128];
	int r = dxr_catalog_parse(body, blen, time(NULL), c, err, sizeof(err));
	free(body);
	if (r != DXR_GET_OK) {
		dxr_log("catalog: %s -- treating as offline\n", err);
		return r;
	}
	// Rollback guard: never accept an older serial than one this machine
	// already verified (a replayed old-but-validly-signed catalog). Each schema
	// keeps its own value, so a schema-1 catalog accepted by an older dxr-get
	// on this machine can never make this one refuse a schema-2 catalog.
	if (verify) {
		const char *value = c->schema == 2 ? "CatalogSerialV2" : "CatalogSerial";
		long long last = 0;
		if (!dxr_os_serial_read(value, &last)) {
			last = 0;
		}
		if (c->serial < last) {
			dxr_log("catalog serial %lld is older than one already seen (%lld) -- refusing it\n", c->serial,
			        last);
			dxr_catalog_free(c);
			return DXR_GET_BAD_SIGNATURE;
		}
		if (c->serial > last) {
			dxr_os_serial_write(value, c->serial);
		}
	}
	dxr_log("catalog ok: schema %d, serial %lld, key %s, expires %s\n", c->schema, c->serial, key_id,
	        jstr(c->doc, "expires"));
	return DXR_GET_OK;
}

/*!
 * The default catalog: schema 2, falling back to schema 1 when schema 2 is
 * not published, unreadable or expired. A schema-2 document whose SIGNATURE
 * or serial is refused does not fall back: that is a refusal, not an absence.
 */
static int
load_default_catalog(bool verify, struct dxr_catalog *c)
{
	bool no_network = false;
	int r = load_catalog(CATALOG_V2, verify, c, &no_network);
	if (r != DXR_GET_OFFLINE || no_network) {
		return r;
	}
	dxr_log("schema-2 catalog not usable -- falling back to schema 1\n");
	return load_catalog(CATALOG_V1, verify, c, &no_network);
}

/*
 * Fetch + verify + install.
 */

//! The verification-weakening switches of this run: all off, except in a test-root-key build.
static struct dxr_dev_switches g_dev = {false, false};

/*!
 * Downloads (resuming a partial file), then checks size, SHA-256 and the
 * signer of one asset (dxr_os_verify_signature: Authenticode, or the detached
 * Ed25519 signature). @p item is the catalog item whose publisher's signers
 * apply.
 */
static int
download_asset(const cJSON *asset, const char *name, dxr_pchar *out_path, size_t cap, const dxr_pchar *dir_override)
{
	const char *sha = jstr(asset, "sha256"), *file = jstr(asset, "file");
	const cJSON *size = cJSON_GetObjectItemCaseSensitive(asset, "size");
	const cJSON *urls = cJSON_GetObjectItemCaseSensitive(asset, "urls");

	dxr_pchar dir[DXR_PATH_MAX];
	if (dir_override) {
		size_t n = 0;
		for (; n + 1 < DXR_PATH_MAX && dir_override[n] != 0; n++) {
			dir[n] = dir_override[n];
		}
		dir[n] = 0;
	} else if (!dxr_os_downloads_dir(dir, DXR_PATH_MAX, true)) {
		return DXR_GET_DOWNLOAD;
	}
	// Named by hash, so a resumed or cached file can only ever be these bytes.
	dxr_pchar part[DXR_PATH_MAX];
	dxr_os_asset_path(out_path, cap, dir, sha, file, "");
	dxr_os_asset_path(part, DXR_PATH_MAX, dir, sha, file, ".part");

	const uint64_t want = (uint64_t)size->valuedouble;
	char got_sha[65] = {0};
	bool have = dxr_os_path_exists(out_path) && dxr_sha256_file(out_path, got_sha) && ascii_ieq(got_sha, sha);
	if (have) {
		dxr_log("%s: using cached " DXR_PF "\n", name, out_path);
	} else {
		dxr_os_delete(out_path);
		const uint64_t resume = dxr_os_file_size(part);
		dxr_log("%s: downloading %s %s (%.1f MB)\n", name, file,
		        jstr(asset, "version") ? jstr(asset, "version") : "", want / 1048576.0);
		if (resume > 0 && resume <= want) {
			dxr_log("%s: resuming at %.1f MB\n", name, resume / 1048576.0);
		}
		bool ok = false;
		const cJSON *u;
		int idx = 0;
		cJSON_ArrayForEach(u, urls)
		{
			if (!cJSON_IsString(u)) {
				continue;
			}
			// The API asset URL (second form) needs the octet-stream Accept to
			// return the bytes instead of JSON. A different URL means a fresh file.
			const bool api = strstr(u->valuestring, "api.github.com") != NULL;
			if (idx++ > 0) {
				dxr_log("  trying mirror %s\n", u->valuestring);
			}
			if (dxr_http_get_file(u->valuestring, part, want, api)) {
				ok = true;
				break;
			}
		}
		if (!ok) {
			dxr_log("%s: download failed\n", name);
			return DXR_GET_DOWNLOAD;
		}
		if (!dxr_sha256_file(part, got_sha) || !ascii_ieq(got_sha, sha)) {
			dxr_os_delete(part);
			dxr_log("%s: SHA-256 mismatch (got %s, catalog %s) -- discarded\n", name, got_sha, sha);
			return DXR_GET_VERIFY;
		}
		if (!dxr_os_rename(part, out_path)) {
			return DXR_GET_DOWNLOAD;
		}
	}
	return DXR_GET_OK;
}

static int
fetch_asset(const struct dxr_catalog *c,
            const cJSON *item,
            const cJSON *asset,
            const char *name,
            dxr_pchar *out_path,
            size_t cap,
            const dxr_pchar *dir_override,
            bool allow_unsigned)
{
	char why[256];
	int r = dxr_asset_check(c, item, asset, NULL, why, sizeof(why));
	if (r != DXR_GET_OK) {
		dxr_log("%s: %s\n", name, why);
		return r;
	}
	r = download_asset(asset, name, out_path, cap, dir_override);
	if (r != DXR_GET_OK) {
		return r;
	}
	return dxr_os_verify_signature(c, item, asset, out_path, name, allow_unsigned);
}

/*
 * The `probe` detect rule: only where a decision is made (a plan's hardware
 * pass, `detect`; `list` / `outdated` only with --probe), a definitive answer
 * at most once per rule per run, and never an install failure.
 */
static struct dxr_probe_cache g_probes;
//! The file probe_fetch verified, for probe_run.
static dxr_pchar g_probe_path[DXR_PATH_MAX];

static int
probe_fetch(void *u,
            const struct dxr_catalog *c,
            const cJSON *item,
            const cJSON *asset,
            const char *platform,
            char *reason,
            size_t reason_size)
{
	(void)u;
	(void)platform;
	const int r = download_asset(asset, "probe", g_probe_path, DXR_PATH_MAX, NULL);
	if (r != DXR_GET_OK) {
		(void)snprintf(reason, reason_size, "%s", r == DXR_GET_VERIFY ? "SHA-256 mismatch" : "download failed");
		return r;
	}
	return dxr_os_probe_verify(c, item, asset, g_probe_path, g_dev.allow_unsigned, reason, reason_size);
}

static int
probe_run(void *u,
          const cJSON *asset,
          const char *signer,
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
	(void)u;
	return dxr_os_probe_run(g_probe_path, asset, signer, g_dev.allow_unsigned, timeout_ms, out, max_out, out_len,
	                        truncated, timed_out, exit_code, reason, reason_size);
}

static void
env_probe(void *u, const struct dxr_catalog *c, const cJSON *item, const cJSON *rule, struct dxr_probe_result *out)
{
	(void)u;
	const struct dxr_probe_ops ops = {
	    .user = NULL,
	    .native_arm64 = dxr_os_native_arm64(),
	    .fetch = probe_fetch,
	    .run = probe_run,
	};
	if (dxr_probe_cached(&g_probes, c, item, rule, &ops, out)) {
		dxr_log("probe (%s): %s -- %s\n", dxr_item_id(item), dxr_probe_outcome_name(out->outcome), out->reason);
	}
}

//! Does any detect rule of @p item have the `probe` kind?
static bool
item_has_probe(const cJSON *item)
{
	const cJSON *r;
	cJSON_ArrayForEach(r, cJSON_GetObjectItemCaseSensitive(item, "detect"))
	{
		const char *k = jstr(r, "kind");
		if (k != NULL && strcmp(k, "probe") == 0) {
			return true;
		}
	}
	return false;
}

static void
now_utc(char *out, size_t n)
{
	time_t t = time(NULL);
	struct tm *g = gmtime(&t);
	if (g == NULL || strftime(out, n, "%Y-%m-%dT%H:%M:%SZ", g) == 0) {
		out[0] = '\0';
	}
}

//! Records what was just installed, so `list --installed`, `outdated` and `uninstall` have something to read.
static void
write_receipt(const struct dxr_step *s)
{
	struct dxr_receipt r;
	memset(&r, 0, sizeof(r));
	(void)snprintf(r.id, sizeof(r.id), "%s", s->id);
	(void)snprintf(r.name, sizeof(r.name), "%s", s->label);
	(void)snprintf(r.item_class, sizeof(r.item_class), "%s",
	               dxr_item_class(s->item) ? dxr_item_class(s->item) : "");
	(void)snprintf(r.publisher, sizeof(r.publisher), "%s",
	               jstr(s->item, "publisher") ? jstr(s->item, "publisher") : "");
	(void)snprintf(r.version, sizeof(r.version), "%s", s->target ? s->target : "");
	const cJSON *u0 = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(s->asset, "urls"), 0);
	(void)snprintf(r.source_url, sizeof(r.source_url), "%s", cJSON_IsString(u0) ? u0->valuestring : "");
	(void)snprintf(r.sha256, sizeof(r.sha256), "%s", jstr(s->asset, "sha256") ? jstr(s->asset, "sha256") : "");
	(void)snprintf(r.file, sizeof(r.file), "%s", jstr(s->asset, "file") ? jstr(s->asset, "file") : "");
	now_utc(r.install_time, sizeof(r.install_time));
	(void)dxr_installed_path(s->item, r.version_path, sizeof(r.version_path));

	// The uninstall command is read NOW, from where the component's installer
	// just wrote it, so `uninstall` needs no catalog (and works offline).
	dxr_os_uninstall_command(s->asset, r.uninstall, sizeof(r.uninstall));
	const cJSON *q;
	cJSON_ArrayForEach(q, cJSON_GetObjectItemCaseSensitive(s->item, "requires"))
	{
		const char *qk = jstr(q, "kind");
		const char *dep = NULL;
		if (qk != NULL && strcmp(qk, "item") == 0) {
			dep = jstr(q, "id");
		} else if (qk != NULL && strcmp(qk, "runtime") == 0) {
			dep = "runtime";
		}
		size_t l = strlen(r.requires_ids);
		if (dep != NULL && l + strlen(dep) + 2 < sizeof(r.requires_ids)) {
			(void)snprintf(r.requires_ids + l, sizeof(r.requires_ids) - l, "%s%s", l ? "," : "", dep);
		}
	}
	if (!dxr_os_receipt_write(&r)) {
		dxr_log("%s: installed, but the install receipt could not be written\n", s->label);
	} else if (r.uninstall[0] == '\0') {
		dxr_log("%s: receipt written (the catalog gives no uninstall command for it)\n", s->label);
	}
}

/*
 * Third-party licence acceptance (dxr-get.md § Third-party licence acceptance).
 */

//! `--accept-license <name>=<sha256>`: what the caller's user accepted on this run.
static struct dxr_acceptance g_accept[DXR_MAX_ACCEPT];
static int g_n_accept = 0;
//! `--accepted-by <user>`: who accepted, as the front end CLAIMS them. Only a hint, recorded as
//! `ClaimedBy`: the engine establishes who accepted itself (the interactive session's user).
static const char *g_accepted_by = NULL;
//! `--front-end <word>`: where the acceptance was given. Evidence only.
static const char *g_front_end = NULL;

//! Two hex strings, case ignored.
static bool
hex_eq(const char *a, const char *b)
{
	for (; *a != '\0' && *b != '\0'; a++, b++) {
		if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) {
			return false;
		}
	}
	return *a == *b;
}

//! The licence text the longest catalog names is a few tens of KB; anything past this is not a licence.
#define TERMS_MAX_BYTES (1024u * 1024u)

/*!
 * Fetch the licence text at @p url and check it is the text the catalog names
 * (@p want_sha). Returns DXR_GET_OK with the text in @p text (malloc'd, the
 * caller frees), DXR_GET_DOWNLOAD when it cannot be fetched, DXR_GET_VERIFY
 * when it is another text. @p actual gets the hash of what was fetched.
 */
static int
fetch_terms(const char *name, const char *url, const char *want_sha, char **text, size_t *len, char actual[65])
{
	*text = NULL;
	*len = 0;
	actual[0] = '\0';
	char *body = NULL;
	size_t blen = 0;
	const int st = dxr_http_get_mem(url, &body, &blen, TERMS_MAX_BYTES);
	if (st != 200 || body == NULL) {
		free(body);
		dxr_log("%s: its licence could not be fetched from %s (%d)\n", name, url, st);
		return DXR_GET_DOWNLOAD;
	}
	if (!dxr_sha256_mem(body, blen, actual) || want_sha == NULL || !hex_eq(actual, want_sha)) {
		dxr_log(
		    "%s: the licence text at %s is not the one the catalog names (sha256 %s, the catalog says %s). "
		    "It cannot be accepted until the catalog is updated; nothing is installed.\n",
		    name, url, actual[0] ? actual : "?", want_sha != NULL && want_sha[0] ? want_sha : "none");
		free(body);
		return DXR_GET_VERIFY;
	}
	*text = body;
	*len = blen;
	return DXR_GET_OK;
}

/*!
 * Is @p text (@p len bytes) a licence text a front end can show exactly
 * (get_terms_text.h)? Logs why not. A text that is not is never accepted.
 */
static bool
terms_displayable(const char *name, const char *text, size_t len)
{
	char why[160];
	if (dxr_terms_decode((const uint8_t *)text, len, NULL, NULL, why, sizeof(why)) == DXR_TERMS_ENC_NONE) {
		dxr_log(
		    "%s: its licence text cannot be shown exactly as it is (%s). Only UTF-8 (with or without a "
		    "BOM) or UTF-16 with a BOM, without control characters, can be accepted; nothing is "
		    "installed until the catalog names such a text.\n",
		    name, why);
		return false;
	}
	return true;
}

/*!
 * Record the evidence of an acceptance given on this run, once the
 * prerequisite it allowed was installed (get_os.h: per machine, Windows only).
 * @p text_path: the kept copy of the accepted text (dxr_os_terms_keep_copy),
 * made before anything ran.
 *
 * Who accepted is established by the platform, never taken from the caller
 * (dxr_os_terms_record). What the front end claims (`--accepted-by`) is
 * recorded beside it, apart.
 */
static bool
record_acceptance(const struct dxr_prereq *q, const struct dxr_step *s, const char *text_path)
{
	char at[32], who[300];
	if (!dxr_terms_name_ok(q->name)) {
		dxr_log("%s: the acceptance of its licence could not be recorded (name)\n", q->name);
		return false;
	}
	now_utc(at, sizeof(at));
	const struct dxr_terms_evidence e = {
	    .name = q->name,
	    .sha256 = q->terms_sha256,
	    .url = q->terms_url,
	    .text_path = text_path,
	    .accepted_at = at,
	    .front_end = g_front_end,
	    .claimed_by = g_accepted_by,
	    .for_item = q->for_id,
	    .version = s->target != NULL ? s->target : "",
	};
	const char *source = "none";
	uint32_t session = 0;
	const int rec = dxr_os_terms_record(&e, who, sizeof(who), &source, &session);
	if (rec > 0) {
		dxr_log(
		    "%s: acceptance of its licence recorded (sha256 %s, by %s [%s, session %lu], the text kept at "
		    "%s)\n",
		    q->name, q->terms_sha256, who[0] ? who : "no interactive user", source, (unsigned long)session,
		    text_path != NULL && text_path[0] ? text_path : "-");
		return true;
	}
	// Installed, with no (complete) evidence of the acceptance: not a silent
	// success (exit 45 at the end of the run), and the next run asks again.
	dxr_log("%s: installed, but the acceptance of its licence could %s (HKLM\\" DXR_ACCEPTED_TERMS_KEY
	        "\\%s); with no record it will be asked for again\n",
	        q->name, rec == 0 ? "be recorded only in part" : "not be recorded", q->name);
	return false;
}

/*!
 * Say why a prerequisite that names a licence stops the plan (exit 44). The
 * hash to accept is never given here, only by `dxr-get terms`, after the text
 * itself. @p what: the item it was asked for ("" for none).
 */
static void
log_needs_acceptance(const char *what, const struct dxr_prereq *q)
{
	// "leia-sr requires accepting LeiaSR Runtime's licence": the item that needs it, then whose licence.
	char req[300];
	dxr_terms_requires(req, sizeof(req), q->for_id[0] != '\0' ? q->for_id : what, q->name);
	if (!dxr_os_terms_supported()) {
		dxr_log(
		    "%s (%s), and dxr-get keeps the evidence of an acceptance on Windows only for now: it cannot "
		    "be installed on this platform. Nothing was installed.\n",
		    req, q->terms_url);
		return;
	}
	dxr_log(
	    "%s: %s -- nothing was installed. Read it with: dxr-get terms \"%s\" (it prints the text, then "
	    "the --accept-license value that accepts exactly that text)\n",
	    req, q->terms_url, q->name);
}

//! The prerequisite row an external step installs, when it names a licence; NULL otherwise.
static const struct dxr_prereq *
step_terms(const struct dxr_plan *p, const struct dxr_step *s)
{
	if (s->kind != DXR_STEP_EXTERNAL || s->prereq < 0 || s->prereq >= p->n_prereqs) {
		return NULL;
	}
	const struct dxr_prereq *q = &p->prereqs[s->prereq];
	return q->terms_url[0] != '\0' ? q : NULL;
}

static bool
step_stops_service(const struct dxr_step *s)
{
	return s->kind == DXR_STEP_EXTERNAL || dxr_class_is_loaded(dxr_item_class(s->item));
}

/*
 * A prerequisite's update on the real machine (get_update.h).
 */

struct update_run
{
	const struct dxr_step *s;
	const dxr_pchar *path;
	bool *was_running; //!< set when a service was found, at any time during the update
};

static bool
upd_in_use(void *ud, const char *dir, char *which, size_t cap)
{
	(void)ud;
	return dxr_os_files_in_use(dir, which, cap);
}

static void
upd_quiesce(void *ud)
{
	const struct update_run *u = (const struct update_run *)ud;
	if (dxr_os_quiesce_service()) {
		*u->was_running = true;
	}
}

static bool
upd_mark(void *ud, const char *name, const char *build)
{
	(void)ud;
	return dxr_os_update_mark(name, build);
}

static int
upd_run(void *ud)
{
	const struct update_run *u = (const struct update_run *)ud;
	return dxr_os_run_installer(u->s->label, u->path, u->s->asset, false);
}

static bool
upd_installed(void *ud, char *out, size_t cap)
{
	const struct update_run *u = (const struct update_run *)ud;
	const char *path = jstr(cJSON_GetObjectItemCaseSensitive(u->s->asset, "installed"), "path");
	return path != NULL && k_env.reg_sz != NULL && k_env.reg_sz(k_env.user, path, out, cap);
}

static void
upd_sleep(void *ud, unsigned ms)
{
	(void)ud;
	dxr_os_sleep_ms(ms);
}

static int
run_update(const struct dxr_plan *p, const struct dxr_step *s, const dxr_pchar *path, bool *was_running)
{
	if (s->prereq < 0 || s->prereq >= p->n_prereqs) {
		dxr_log("%s: nothing to check its update against; not updated\n", s->label);
		return DXR_GET_NOT_UPDATED;
	}
	struct update_run u = {s, path, was_running};
	const struct dxr_update_ops ops = {&u, upd_in_use, upd_quiesce, upd_mark, upd_run, upd_installed, upd_sleep};
	const struct dxr_external_offer *o = &p->prereqs[s->prereq].offer;
	return dxr_update_run(&ops, s->label, o->dir, o->build);
}

/*!
 * Runs a plan: download and verify EVERYTHING first, then stop the service
 * once, run the installers in plan order (prerequisites first), write a
 * receipt per item, start the service once.
 */
static int
execute_plan(const struct dxr_catalog *c, struct dxr_plan *p, bool no_start, const char *retry_hint)
{
	static dxr_pchar paths[DXR_MAX_STEPS][DXR_PATH_MAX];
	// The kept copy of each text accepted on this run (UTF-8), by prerequisite row.
	static char text_paths[DXR_MAX_PREREQS][1024];
	memset(text_paths, 0, sizeof(text_paths));
	// A prerequisite that names its licence runs only when that exact text was
	// accepted. The plan was judged on the catalog's hash; here the text the
	// link serves now must be that text, one a front end can show exactly, and
	// a text accepted on this run is kept (keyed by its hash) before anything
	// runs: evidence that cannot be kept is no evidence, so nothing installs.
	for (int i = 0; i < p->n; i++) {
		struct dxr_step *s = &p->steps[i];
		const struct dxr_prereq *q = dxr_step_needs_work(s) ? step_terms(p, s) : NULL;
		if (q == NULL) {
			continue;
		}
		char req[300];
		dxr_terms_requires(req, sizeof(req), q->for_id, q->name);
		if (!dxr_os_terms_supported()) {
			dxr_log(
			    "%s (%s), and dxr-get keeps the evidence of an acceptance on Windows only for now: it "
			    "cannot be installed on this platform. Nothing was installed.\n",
			    req, q->terms_url);
			return DXR_GET_NEEDS_ACCEPTANCE;
		}
		if (!q->terms_accepted) {
			dxr_log("%s: %s. Nothing was installed.\n", req, q->terms_url);
			return DXR_GET_NEEDS_ACCEPTANCE;
		}
		char *text = NULL, actual[65];
		size_t len = 0;
		int tr = fetch_terms(q->name, q->terms_url, q->terms_sha256, &text, &len, actual);
		if (tr == DXR_GET_OK && !terms_displayable(q->name, text, len)) {
			tr = DXR_GET_VERIFY;
		}
		if (tr == DXR_GET_OK && q->accepted_now) {
			char why[200];
			if (!dxr_os_terms_keep_copy(q->terms_sha256, text, len, text_paths[s->prereq],
			                            sizeof(text_paths[s->prereq]), why, sizeof(why))) {
				dxr_log("%s: a verified copy of the accepted licence text could not be kept (%s).\n",
				        q->name, why);
				tr = DXR_GET_VERIFY;
			}
		}
		free(text);
		if (tr != DXR_GET_OK) {
			dxr_log("Nothing was installed.\n");
			return tr;
		}
	}
	// A network failure halfway must not leave a new runtime next to an
	// ABI-stale plug-in, or an item without the prerequisite it needs.
	for (int i = 0; i < p->n; i++) {
		struct dxr_step *s = &p->steps[i];
		if (!dxr_step_needs_work(s)) {
			continue;
		}
		int r = fetch_asset(c, s->item, s->asset, s->label, paths[i], DXR_PATH_MAX, NULL, g_dev.allow_unsigned);
		if (r != DXR_GET_OK) {
			dxr_log("Nothing was installed. Not installed:");
			for (int j = 0; j < p->n; j++) {
				if (dxr_step_needs_work(&p->steps[j])) {
					dxr_log(" %s%s", p->steps[j].label, j + 1 < p->n ? ";" : "");
				}
			}
			dxr_log("\n");
			if (r == DXR_GET_DOWNLOAD) {
				dxr_log(
				    "The download could not be completed (no connection, or the server is "
				    "unreachable). "
				    "What was fetched is kept and resumes next time: %s\n",
				    retry_hint);
			}
			return r;
		}
	}
	// Same order as the bundle (#461/#342): nothing may hold the runtime's or a
	// plug-in's DLLs while their installers replace them -- an NSIS /S install
	// skips a locked file silently -- and the service starts once, at the end,
	// at the user's integrity level. An application-only plan leaves it alone.
	bool touches_service = false;
	for (int i = 0; i < p->n; i++) {
		touches_service =
		    touches_service || (dxr_step_needs_work(&p->steps[i]) && step_stops_service(&p->steps[i]));
	}
	bool updates = false;
	for (int i = 0; i < p->n; i++) {
		updates = updates || (dxr_step_needs_work(&p->steps[i]) && p->steps[i].update);
	}
	bool was_running = !touches_service ? false : updates ? dxr_os_quiesce_service() : dxr_os_stop_service();
	int r = DXR_GET_OK;
	bool unrecorded = false;
	for (int i = 0; i < p->n && r == DXR_GET_OK; i++) {
		struct dxr_step *s = &p->steps[i];
		if (!dxr_step_needs_work(s)) {
			continue;
		}
		r = s->update ? run_update(p, s, paths[i], &was_running)
		              : dxr_os_run_installer(s->label, paths[i], s->asset, s->rebuild);
		if (r == DXR_GET_OK && s->kind == DXR_STEP_EXTERNAL && !s->update) {
			(void)dxr_os_update_mark(s->label, NULL); // installed anew: no update of it is pending
		}
		if (r == DXR_GET_OK && s->kind == DXR_STEP_ITEM) {
			write_receipt(s);
		}
		const struct dxr_prereq *q = r == DXR_GET_OK ? step_terms(p, s) : NULL;
		if (q != NULL && q->accepted_now &&
		    !record_acceptance(q, s, text_paths[s->prereq][0] != '\0' ? text_paths[s->prereq] : NULL)) {
			unrecorded = true; // the rest still installs: what was accepted is installed
		}
	}
	// #2713: a failed child install (exit 6: a program holds the client DLL)
	// must leave the machine as it was found -- restart the service only if it
	// was running before. A successful install starts it as always. The service
	// is single-instance, so racing the installer's own restore-on-abort is
	// harmless.
	if (touches_service && !no_start && (r == DXR_GET_OK || was_running)) {
		dxr_os_start_service();
	}
	if (r == DXR_GET_OK && unrecorded) {
		r = DXR_GET_TERMS_NOT_RECORDED;
	}
	return r;
}

/*
 * Offline: say what was not done and how to get it later. Never a hang: the
 * catalog fetch that led here is bounded (timeouts, four attempts).
 */
static void
report_offline(const char *cmd, const char *target, bool json)
{
	char hint[256];
	if (target != NULL && strcmp(target, "--default") == 0) {
		(void)snprintf(hint, sizeof(hint), "dxr-get install --default");
	} else if (target != NULL) {
		(void)snprintf(hint, sizeof(hint), "dxr-get %s %s", strcmp(cmd, "plan") == 0 ? "ensure-for" : cmd,
		               target);
	} else {
		(void)snprintf(hint, sizeof(hint), "dxr-get %s", cmd);
	}
	dxr_log("OFFLINE: the DisplayXR catalog could not be reached (or it has expired).\n");
	if (target != NULL) {
		dxr_log("Skipped: %s%s. Nothing was downloaded, installed or changed.\n", target,
		        strcmp(cmd, "install") == 0 ? "" : " and whatever it needs");
	} else {
		dxr_log("Skipped: %s. Nothing was changed.\n", cmd);
	}
	dxr_log("What is already installed keeps working. To get it later, connect and run: %s\n", hint);
	if (json) {
		cJSON *o = cJSON_CreateObject();
		cJSON_AddBoolToObject(o, "offline", 1);
		cJSON_AddStringToObject(o, "reason", "catalog unreachable or expired");
		cJSON *sk = cJSON_AddArrayToObject(o, "skipped");
		cJSON_AddItemToArray(sk, cJSON_CreateString(target ? target : cmd));
		cJSON_AddStringToObject(o, "retry", hint);
		print_json(o);
	}
}

/*
 * Verbs.
 */

static void
usage(void)
{
	dxr_log(
	    "dxr-get -- fetch, verify, install and remove DisplayXR components from the signed catalog\n"
	    "\n"
	    "  dxr-get [--catalog <url|file>] plan --for <item> | --default [--min-runtime X.Y.Z] [--json]\n"
	    "  dxr-get [--catalog <url|file>] ensure-for <item> [--min-runtime X.Y.Z] [--yes] [--no-start-service]\n"
	    "  dxr-get [--catalog <url|file>] fetch <item> [--out <dir>]\n"
	    "  dxr-get [--catalog <url|file>] install <item>... | --default [--yes] [--json] [--no-start-service]\n"
	    "  dxr-get [--catalog <url|file>] terms <prerequisite name> [--json]\n"
	    "  dxr-get [--catalog <url|file>] vendor-setup <id>\n"
	    "                       (Windows, NOT elevated) download a vendor's own installer from the vendor,\n"
	    "                       check it and open it; the user accepts the vendor's licence in it\n"
	    "  dxr-get [--catalog <url|file>] detect [--json]\n"
	    "  dxr-get [--catalog <url|file>] catalog\n"
	    "  dxr-get [--catalog <url|file>] list [--json]\n"
	    "  dxr-get [--catalog <url|file>] outdated [--json]\n"
	    "  dxr-get list --installed [--json]\n"
	    "  dxr-get uninstall <id>... [--json] [--no-start-service]\n"
	    "\n"
	    "  --default            the catalog's recommended items plus high-confidence hardware matches\n"
	    "  --no-probe           never download or start a catalog `probe` detect program\n"
	    "  --probe              (list, outdated) run it as well; by default only plan, ensure-for,\n"
	    "                       install and detect do\n"
	    "  --no-runtime         (plan, ensure-for, install, list) never install or upgrade the runtime\n"
	    "                       itself; an item that would need it is refused with exit 41\n"
	    "  --again              (install, one item) run its installer again although it is current: the\n"
	    "                       same version over itself. Never a downgrade, never the runtime\n"
	    "  --assume-runtime V   (list, plan) answer as if runtime V were installed\n"
	    "  --assume-abi C=N     with --assume-runtime: that runtime implements major N of class C\n"
	    "  --update-prerequisites (install <item>) also update a prerequisite that is present when the\n"
	    "                       catalog has a newer public build of it. Never done without this switch\n"
	    "  --accept-license <name>=<sha256>\n"
	    "                       (plan, ensure-for, install; repeatable) the user accepted the licence\n"
	    "                       of prerequisite <name>, the text with that SHA-256 (`terms` shows it).\n"
	    "                       A prerequisite that names a licence is never installed without it\n"
	    "  --front-end <word>   where the acceptance was given: recorded with it\n"
	    "  --accepted-by <user> the front end's word for who accepted: recorded apart, as ClaimedBy.\n"
	    "                       Who accepted is the interactive session's user, found by dxr-get itself\n"
	    "  --log-pipe <token>   also send every message to the named pipe dxr-get-log-<token> (32 hex\n"
	    "                       digits) that the calling front end created; dxr-get writes to no file\n"
	    "  several items        install / uninstall: each is judged and run alone, in order; one that\n"
	    "                       cannot be done is reported and skipped; exit = the first failure\n"
	    "\n"
	    "items: the ids `dxr-get list` shows (the schema-1 names runtime, leia_plugin, browser still work)\n"
	    "exit: 0 ok, 2 usage, 10 offline/expired catalog, 11 bad signature, 20 download,\n"
	    "      21 verification, 30 installer failed, 40 not fetchable, 41 not compatible with the\n"
	    "      installed runtime, 42 not installed, 43 cannot uninstall, 44 a prerequisite's licence\n"
	    "      is not accepted, 45 installed but the licence acceptance could not be recorded,\n"
	    "      50 needs elevation; vendor-setup: 46 not installed (cancelled or failed), 47 still open,\n"
	    "      48 installed but its installer reported a problem, 51 must not be elevated;\n"
	    "      --update-prerequisites: 49 a program holds its files (nothing changed), 52 not updated\n");
}

struct vendor_ask
{
	const char *item_id;
	const cJSON *req;
};

//! Whether the prerequisite `vendor-setup` is about is here, as `list` judges it.
static bool
vendor_present(void *user)
{
	char why[256];
	const struct vendor_ask *a = user;
	return dxr_external_present(a->item_id, a->req, &k_env, why, sizeof(why));
}

/*!
 * `vendor-setup <id>`: download a vendor's own installer from the vendor,
 * check it, and run it with its window shown (get_vendor_setup.h). Only ever
 * on its own request: no plan, `install` or `ensure-for` does this.
 */
static int
cmd_vendor_setup(const struct dxr_catalog *c, const char *id)
{
	static struct dxr_vendor_setup s;
	const cJSON *req = NULL;
	char why[256];
	if (!dxr_find_vendor_setup(c, id, &s, &req, why, sizeof(why))) {
		dxr_log("%s: %s\n", id, why);
		return DXR_GET_NOT_FETCHABLE;
	}
	struct vendor_ask ask = {s.rule->item_id, req};
	return dxr_os_vendor_setup(&s, vendor_present, &ask);
}

/*!
 * `terms <name>`: the licence text of an external prerequisite, fetched and
 * checked against the hash the catalog names, for a front end to show before
 * it asks its user to accept it. Read-only: never needs elevation.
 */
static int
cmd_terms(const struct dxr_catalog *c, const char *name, bool json)
{
	const cJSON *r = dxr_find_terms(c, name);
	if (r == NULL) {
		dxr_log("%s: no prerequisite of that name names a licence in the catalog\n", name);
		return DXR_GET_NOT_FETCHABLE;
	}
	const char *pname = jstr(r, "name"), *url = jstr(r, "terms_url"), *sha = jstr(r, "terms_sha256");
	const cJSON *sz = cJSON_GetObjectItemCaseSensitive(r, "terms_size");
	const bool recorded = dxr_terms_accepted(&k_env, NULL, 0, pname, sha, NULL);
	char *text = NULL, actual[65], why[160] = {0};
	size_t len = 0;
	const int fetched = fetch_terms(pname, url, sha, &text, &len, actual);
	// The bytes go out exactly as hashed (base64): JSON strings cannot carry a
	// NUL or invalid UTF-8, and a UTF-16 text is neither. The encoding found
	// tells the front end how to decode them; it decodes them itself, with the
	// same strict rules (get_terms_text.h), and offers acceptance only then.
	char *shown = NULL;
	size_t shown_len = 0;
	const enum dxr_terms_encoding enc =
	    text != NULL ? dxr_terms_decode((const uint8_t *)text, len, &shown, &shown_len, why, sizeof(why))
	                 : DXR_TERMS_ENC_NONE;
	int code = fetched;
	if (fetched == DXR_GET_OK && enc == DXR_TERMS_ENC_NONE) {
		(void)terms_displayable(pname, text, len); // logs why
		code = DXR_GET_VERIFY;
	}
	// Shown as accepted only when this exact text was verified here: a record
	// for the catalog's hash next to bytes that do not match it is not that.
	const bool accepted = recorded && code == DXR_GET_OK;
	if (json) {
		char *b64 = text != NULL ? dxr_base64_encode((const uint8_t *)text, len) : NULL;
		const struct dxr_terms_report rep = {
		    .name = pname,
		    .url = url,
		    .sha256 = sha,
		    .size = cJSON_IsNumber(sz) ? sz->valuedouble : 0,
		    .actual_sha256 = actual,
		    .fetched = fetched,
		    .code = code,
		    .recorded = recorded,
		    .bytes_base64 = b64,
		    .encoding = enc != DXR_TERMS_ENC_NONE ? dxr_terms_encoding_word(enc) : NULL,
		    .display_error = (text != NULL && enc == DXR_TERMS_ENC_NONE) ? why : NULL,
		};
		cJSON *o = dxr_terms_report_json(&rep);
		free(b64);
		print_json(o);
	} else if (shown != NULL) {
		dxr_log("%s licence (%s, sha256 %s, %s)%s:\n", pname, url, sha, dxr_terms_encoding_word(enc),
		        accepted ? " -- already accepted on this machine" : "");
		(void)fwrite(shown, 1, shown_len, stdout);
		if (shown_len > 0 && shown[shown_len - 1] != '\n') {
			(void)fputc('\n', stdout);
		}
		(void)fflush(stdout);
		if (!accepted && code == DXR_GET_OK && sha != NULL) {
			// The hash to accept is given only here, after the text itself, so a
			// script cannot be told how to accept a text nobody was shown.
			dxr_log("To accept exactly this text: --accept-license \"%s=%s\"\n", pname, sha);
		}
	}
	free(shown);
	free(text);
	return code;
}

static int
cmd_detect(const struct dxr_catalog *c, bool json)
{
	struct dxr_edid_id ids[MAX_EDIDS];
	int n = env_edids(NULL, ids, MAX_EDIDS);
	cJSON *o = cJSON_CreateObject();
	cJSON *e = cJSON_AddArrayToObject(o, "edids");
	for (int i = 0; i < n; i++) {
		cJSON *x = cJSON_CreateObject();
		cJSON_AddNumberToObject(x, "man", ids[i].man);
		cJSON_AddNumberToObject(x, "prod", ids[i].prod);
		cJSON_AddItemToArray(e, x);
		if (!json) {
			printf("monitor EDID man=%u (0x%04X) prod=%u (0x%04X)\n", ids[i].man, ids[i].man, ids[i].prod,
			       ids[i].prod);
		}
	}
	// Present USB devices: the evidence the `usb` rule kind reads (#2737).
	struct dxr_usb_id usb[MAX_USB];
	int n_usb = env_usb(NULL, usb, MAX_USB);
	cJSON *u = cJSON_AddArrayToObject(o, "usb");
	for (int i = 0; i < n_usb; i++) {
		cJSON *x = cJSON_CreateObject();
		cJSON_AddNumberToObject(x, "vid", usb[i].vid);
		cJSON_AddNumberToObject(x, "pid", usb[i].pid);
		cJSON_AddItemToArray(u, x);
		if (!json) {
			printf("USB device %04X:%04X\n", usb[i].vid, usb[i].pid);
		}
	}
	// One entry per item that has detect rules, of any class: in the
	// `detected_items` list (#2742), in `display_plugins` (#2737) when it is a
	// display processor, and -- for one release -- also as an object keyed by
	// the name a schema-1 caller knows it by (so `leia_plugin` keeps its key).
	const cJSON *probe_item = NULL; // the first item with a `probe` rule
	cJSON *all = cJSON_AddArrayToObject(o, "detected_items");
	cJSON *dps = cJSON_AddArrayToObject(o, "display_plugins");
	const cJSON *it;
	cJSON_ArrayForEach(it, c->items)
	{
		const cJSON *rules = cJSON_GetObjectItemCaseSensitive(it, "detect");
		// §5.6.6: a research item is never "detected" (it installs only when named).
		if (!cJSON_IsArray(rules) || dxr_item_find(c, dxr_item_id(it)) != it || dxr_item_research(it)) {
			continue;
		}
		char why_hi[256], why_any[256];
		bool hi = dxr_detect_item(c, it, &k_env, true, why_hi, sizeof(why_hi));
		bool any = hi || dxr_detect_item(c, it, &k_env, false, why_any, sizeof(why_any));
		if (item_has_probe(it) && probe_item == NULL) {
			probe_item = it;
		}
		const char *name = dxr_item_legacy_name(it);
		cJSON *l = cJSON_AddObjectToObject(o, name);
		cJSON_AddBoolToObject(l, "match", any);
		cJSON_AddBoolToObject(l, "high_confidence", hi);
		cJSON_AddStringToObject(l, "evidence", hi ? why_hi : why_any);
		cJSON_AddStringToObject(l, "id", dxr_item_id(it));
		const char *cls = dxr_item_class(it);
		cJSON *d = cJSON_CreateObject();
		cJSON_AddStringToObject(d, "id", dxr_item_id(it));
		cJSON_AddStringToObject(d, "component", name);
		cJSON_AddStringToObject(d, "label", dxr_item_label(it));
		cJSON_AddStringToObject(d, "class", cls != NULL ? cls : "");
		cJSON_AddBoolToObject(d, "match", any);
		cJSON_AddBoolToObject(d, "high_confidence", hi);
		cJSON_AddStringToObject(d, "evidence", hi ? why_hi : why_any);
		if (cls != NULL && strcmp(cls, "display_processor") == 0) {
			cJSON_AddItemToArray(dps, cJSON_Duplicate(d, true));
		}
		cJSON_AddItemToArray(all, d);
		if (!json) {
			printf("%s: %s%s%s\n", name,
			       any ? (hi ? "MATCH (high confidence)" : "match (low confidence)") : "no match",
			       any ? " -- " : "", hi ? why_hi : why_any);
		}
	}
	// The probe: what it answered, or why it was not run.
	cJSON *p = NULL;
	if (g_probes.n > 0) {
		p = dxr_probe_result_json(&g_probes.slot[0].result);
		cJSON_AddStringToObject(p, "item", g_probes.slot[0].item_id);
	} else {
		p = cJSON_CreateObject();
		cJSON_AddBoolToObject(p, "ran", false);
		cJSON_AddStringToObject(p, "outcome", "not_run");
		cJSON_AddStringToObject(p, "reason",
		                        probe_item != NULL ? "skipped: a cheaper detect rule of the item matched first"
		                                           : "skipped: the catalog has no probe rule");
		cJSON_AddArrayToObject(p, "devices");
		if (probe_item != NULL) {
			cJSON_AddStringToObject(p, "item", dxr_item_id(probe_item));
		}
	}
	if (!json) {
		const cJSON *pr = cJSON_GetObjectItemCaseSensitive(p, "reason");
		const cJSON *po = cJSON_GetObjectItemCaseSensitive(p, "outcome");
		printf("probe: %s -- %s\n", cJSON_IsString(po) ? po->valuestring : "",
		       cJSON_IsString(pr) ? pr->valuestring : "");
	}
	cJSON_AddItemToObject(o, "probe", p);
	if (json) {
		print_json(o);
	} else {
		cJSON_Delete(o);
		(void)fflush(stdout);
	}
	return DXR_GET_OK;
}

static void
print_table(const cJSON *arr, const char *ver_key, const char *avail_key, const char *empty)
{
	const cJSON *x;
	int rows = 0;
	cJSON_ArrayForEach(x, arr)
	{
		const char *avail = avail_key ? jstr(x, avail_key) : NULL;
		const char *state = jstr(x, "state");
		if (rows++ == 0) {
			printf("%-28s %-22s %-12s %-12s %s\n", "ID", "CLASS", "INSTALLED", avail_key ? "AVAILABLE" : "",
			       avail_key ? "STATE" : "INSTALLED AT");
		}
		printf("%-28s %-22s %-12s %-12s %s\n", jstr(x, "id"), jstr(x, "class") ? jstr(x, "class") : "",
		       jstr(x, ver_key) ? jstr(x, ver_key) : "-", avail ? avail : (avail_key ? "-" : ""),
		       avail_key ? (state ? state : "") : (jstr(x, "install_time") ? jstr(x, "install_time") : ""));
	}
	if (rows == 0) {
		printf("%s\n", empty);
	}
	(void)fflush(stdout);
}

static int
cmd_list_installed(bool json)
{
	static struct dxr_receipt all[MAX_RECEIPTS];
	int n = dxr_os_receipts_all(all, MAX_RECEIPTS);
	cJSON *arr = dxr_list_receipts(&k_env, all, n);
	if (json) {
		cJSON *o = cJSON_CreateObject();
		cJSON_AddItemToObject(o, "installed", arr);
		print_json(o);
	} else {
		print_table(arr, "version", NULL,
		            "Nothing was installed through dxr-get on this machine. (Components installed by their own "
		            "installers have no receipt; `dxr-get list` shows them.)");
		cJSON_Delete(arr);
	}
	return DXR_GET_OK;
}

static int
cmd_list(const struct dxr_catalog *c, bool outdated, bool json, bool fixed_runtime)
{
	cJSON *arr = dxr_list_catalog(c, &k_env, outdated, fixed_runtime);
	if (json) {
		cJSON *o = cJSON_CreateObject();
		cJSON_AddNumberToObject(o, "schema", c->schema);
		cJSON_AddItemToObject(o, outdated ? "outdated" : "items", arr);
		print_json(o);
	} else {
		print_table(arr, "installed", "available",
		            outdated ? "Everything installed is at the catalog's version."
		                     : "The catalog lists no items.");
		cJSON_Delete(arr);
	}
	return DXR_GET_OK;
}

//! Several items on one command line: the per-item `--json` objects are collected here and
//! printed as one document at the end. NULL for the single-item verbs, whose output is unchanged.
static cJSON *g_multi_items = NULL;

static int
uninstall_result(const char *id, int code, const char *result, const char *detail, bool json)
{
	// With --json the reason is in the document, and the caller says it: logging it as well
	// made `displayxr-cli catalog uninstall` print a refusal twice (it inherits this stderr).
	if (!json) {
		dxr_log("%s: %s%s%s\n", id, result, detail[0] ? " -- " : "", detail);
	}
	if (json) {
		cJSON *o = cJSON_CreateObject();
		cJSON_AddStringToObject(o, "id", id);
		cJSON_AddStringToObject(o, "result", result);
		cJSON_AddNumberToObject(o, "exit", code);
		if (detail[0]) {
			cJSON_AddStringToObject(o, "detail", detail);
		}
		if (g_multi_items != NULL) {
			cJSON_AddItemToArray(g_multi_items, o);
		} else {
			print_json(o);
		}
	}
	return code;
}

/*!
 * The end of one item of a several-item run: a line a front end can read back
 * from `--log-pipe` (`result: <id>: <exit code> <word>`), and the running exit code.
 */
static void
multi_note(const char *id, int code, const char *word, int *first)
{
	dxr_log("result: %s: %d %s\n", id, code, word);
	if (*first == DXR_GET_OK && code != DXR_GET_OK) {
		*first = code;
	}
}

//! Print the several-item `--json` document and return the exit code: the first failure.
static int
multi_finish(bool json, int first)
{
	if (json) {
		print_json(dxr_multi_json(g_multi_items, NULL));
	} else {
		cJSON_Delete(g_multi_items);
	}
	g_multi_items = NULL;
	return first;
}

//! `uninstall <id>`: needs no catalog and no network. Everything comes from the receipt.
static int
cmd_uninstall(const char *id, bool json, bool no_start)
{
	static struct dxr_receipt all[MAX_RECEIPTS];
	struct dxr_receipt r;
	char detail[700];
	const char *result = "";
	const bool have = dxr_os_receipt_read(id, &r);
	int n = dxr_os_receipts_all(all, MAX_RECEIPTS);
	int check = dxr_uninstall_check(have ? &r : NULL, all, n, is_admin(), &result, detail, sizeof(detail));
	if (check != DXR_GET_OK) {
		return uninstall_result(id, check, result, detail, json);
	}
	const bool loaded = dxr_class_is_loaded(r.item_class);
	const bool is_runtime = strcmp(r.item_class, "runtime") == 0;
	bool was_running = loaded ? dxr_os_stop_service() : false;
	int rc = dxr_os_run_uninstaller(r.name[0] ? r.name : id, r.uninstall);
	bool gone = rc == DXR_GET_OK;
	if (rc == DXR_GET_OK && r.version_path[0] != '\0') {
		// An NSIS uninstaller copies itself to %TEMP% and returns at once. The
		// component is gone when its version value is; wait a bounded time.
		char v[64];
		for (unsigned waited = 0;; waited += 500) {
			gone = !dxr_version_read(&k_env, r.version_path, v, sizeof(v));
			if (gone || waited >= UNINSTALL_SETTLE_MS) {
				break;
			}
			dxr_os_sleep_ms(500);
		}
	}
	if (loaded && !is_runtime && !no_start && (was_running || gone)) {
		dxr_os_start_service();
	}
	if (rc != DXR_GET_OK) {
		return uninstall_result(id, DXR_GET_CHILD, "failed", "the uninstaller did not finish successfully",
		                        json);
	}
	if (!gone) {
		return uninstall_result(
		    id, DXR_GET_CHILD, "failed",
		    "the uninstaller returned, but the component still reports an installed version; "
		    "the receipt is kept",
		    json);
	}
	dxr_os_receipt_delete(id);
	(void)snprintf(detail, sizeof(detail), "%s %s removed", r.name[0] ? r.name : id, r.version);
	return uninstall_result(id, DXR_GET_OK, "uninstalled", detail, json);
}

/*!
 * `install <item>` (@p arg) or `install --default` (@p arg NULL). With
 * @p multi it is one item of a several-item run: the plan JSON goes into the
 * collected document instead of stdout, and @p word gets the result word.
 * Without it, the output is the single-item verb's, byte for byte.
 */
static int
install_one(const struct dxr_catalog *c,
            const char *arg,
            const char *min_runtime,
            const struct dxr_plan_opts *opts,
            bool json,
            bool no_start,
            bool multi,
            const char **word)
{
	static struct dxr_plan p;
	char hint[200];
	const bool use_default = arg == NULL;
	const char *what = use_default ? "the default set" : arg;
	if (use_default) {
		// The recommended set plus high-confidence hardware matches. An
		// item of the set that cannot be installed here is listed as
		// skipped in the plan and does not fail the rest.
		dxr_make_default_plan(c, &k_env, opts, &p);
	} else {
		// A named item: a missing prerequisite is installed even when the item
		// itself is current (accepting a declined licence later).
		struct dxr_plan_opts named = {0};
		if (opts != NULL) {
			named = *opts;
		}
		named.prereqs_of_current = true;
		dxr_make_plan(c, &k_env, arg, min_runtime, DXR_PLAN_INSTALL, &named, &p);
	}
	char *js = json ? dxr_plan_json(&p) : NULL;
	if (json && !multi) {
		printf("%s\n", js);
		(void)fflush(stdout);
	} else if (!json) {
		dxr_plan_text(&p, stdout);
	}
	int r = DXR_GET_OK;
	const enum dxr_install_verdict v = dxr_install_judge(&p, is_admin());
	switch (v) {
	case DXR_INSTALL_INCOMPATIBLE:
		dxr_log("%s: not compatible -- %s\n", what, p.gate_reason);
		r = DXR_GET_INCOMPATIBLE;
		break;
	case DXR_INSTALL_NOTHING:
		for (int i = 0; i < p.n; i++) {
			if (p.steps[i].is_target && p.steps[i].state == DXR_ST_OK) {
				dxr_log("%s: %s installed, catalog has %s -- nothing to do (never downgrades)\n",
				        p.steps[i].component, p.steps[i].installed,
				        p.steps[i].target ? p.steps[i].target : "no build");
			}
		}
		r = DXR_GET_OK;
		break;
	case DXR_INSTALL_NEEDS_ACCEPTANCE:
		for (int i = 0; i < p.n_prereqs; i++) {
			if (p.prereqs[i].needs_acceptance) {
				log_needs_acceptance(what, &p.prereqs[i]);
			}
		}
		r = DXR_GET_NEEDS_ACCEPTANCE;
		break;
	case DXR_INSTALL_NEEDS_ADMIN:
		dxr_log("installing needs an elevated process\n");
		r = DXR_GET_NEEDS_ADMIN;
		break;
	case DXR_INSTALL_NOT_FETCHABLE:
		dxr_log("%s: nothing fetchable in the catalog -- %s\n", what, p.gate_reason);
		r = DXR_GET_NOT_FETCHABLE;
		break;
	case DXR_INSTALL_PREREQS_ONLY:
		dxr_log("%s: current; installing its prerequisite\n", what);
		/* fall through */
	default:
		(void)snprintf(hint, sizeof(hint), "dxr-get install %s", use_default ? "--default" : arg);
		r = execute_plan(c, &p, no_start, hint);
		break;
	}
	// `install --default`: an item left out of the set because a prerequisite's
	// licence is not accepted is not a silent success.
	if (use_default && p.skipped_for_acceptance > 0 &&
	    (r == DXR_GET_OK && (v == DXR_INSTALL_PROCEED || v == DXR_INSTALL_NOTHING))) {
		for (int i = 0; i < p.n_prereqs; i++) {
			if (p.prereqs[i].needs_acceptance) {
				dxr_log("%s: not installed: %s's licence is not accepted: %s\n", p.prereqs[i].for_id,
				        p.prereqs[i].name, p.prereqs[i].terms_url);
			}
		}
		r = DXR_GET_NEEDS_ACCEPTANCE;
	}
	if (word != NULL) {
		*word = dxr_install_result_word(v, r);
	}
	if (multi && json) {
		cJSON_AddItemToArray(g_multi_items, dxr_install_item_json(what, r, dxr_install_result_word(v, r), js));
	}
	if (js != NULL) {
		cJSON_free(js);
	}
	return r;
}

int
dxr_main(int argc, char **argv)
{
	// DXR_GET_CATALOG redirects to another catalog (a test or staging copy). It
	// grants nothing: that catalog must still carry a valid signature from a
	// compiled-in key, and the serial guard still applies.
	const char *catalog_where = getenv("DXR_GET_CATALOG");
	dxr_os_env_init(&k_env);
	k_env.probe = env_probe;
	const char *cmd = NULL, *arg = NULL, *for_c = NULL, *min_runtime = NULL, *out_dir = NULL, *log_token = NULL;
	// Every item named. Only `install` and `uninstall` take more than one.
	const char *ids[DXR_MAX_IDS];
	int n_ids = 0;
	bool json = false, yes = false, no_verify = false, no_start = false, installed_only = false;
	bool use_default = false, no_probe = false, want_probe = false;
	struct dxr_plan_opts opts = {.accepted = g_accept};
	// Before anything is read from it: no argument may hold a control character.
	// An item id with a line feed in it would otherwise write a second line into
	// the log a front end reads results from.
	for (int i = 1; i < argc; i++) {
		if (!dxr_arg_ok(argv[i])) {
			dxr_log("argument %d holds a control character -- refused\n", i);
			return DXR_GET_USAGE;
		}
	}
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (strcmp(a, "--catalog") == 0 && i + 1 < argc) {
			catalog_where = argv[++i];
		} else if (strcmp(a, "--no-verify-catalog") == 0) {
			no_verify = true;
		} else if (strcmp(a, "--for") == 0 && i + 1 < argc) {
			for_c = argv[++i];
		} else if (strcmp(a, "--min-runtime") == 0 && i + 1 < argc) {
			min_runtime = argv[++i];
		} else if (strcmp(a, "--out") == 0 && i + 1 < argc) {
			out_dir = argv[++i];
		} else if (strcmp(a, "--json") == 0) {
			json = true;
		} else if (strcmp(a, "--yes") == 0) {
			yes = true;
		} else if (strcmp(a, "--installed") == 0) {
			installed_only = true;
		} else if (strcmp(a, "--default") == 0) {
			use_default = true;
		} else if (strcmp(a, "--no-runtime") == 0) {
			opts.no_runtime = true;
		} else if (strcmp(a, "--again") == 0) {
			opts.again = true;
		} else if (strcmp(a, "--update-prerequisites") == 0) {
			opts.update_prereqs = true;
		} else if (strcmp(a, "--assume-runtime") == 0 && i + 1 < argc) {
			k_env.assume_runtime = argv[++i];
		} else if (strcmp(a, "--assume-abi") == 0 && i + 1 < argc) {
			// <class>=<major>, e.g. display_processor=5. argv outlives the run,
			// so the class name is cut in place.
			char *eq = strchr(argv[++i], '=');
			if (eq == NULL || eq == argv[i] || k_env.n_assume_abi >= 8) {
				usage();
				return DXR_GET_USAGE;
			}
			*eq = '\0';
			k_env.assume_abi[k_env.n_assume_abi].item_class = argv[i];
			k_env.assume_abi[k_env.n_assume_abi].major = atoi(eq + 1);
			k_env.n_assume_abi++;
		} else if (strcmp(a, "--log-pipe") == 0 && i + 1 < argc) {
			// A token, never a path: this process may be elevated and its caller not.
			log_token = argv[++i];
			if (!dxr_log_token_ok(log_token)) {
				dxr_log("--log-pipe takes a token of 32 lowercase hex digits, not a path or a name\n");
				return DXR_GET_USAGE;
			}
		} else if (strcmp(a, "--no-probe") == 0) {
			no_probe = true; // detect from the cheap rules only: start no program
		} else if (strcmp(a, "--probe") == 0) {
			want_probe = true; // list / outdated: run the probe as well
		} else if (strcmp(a, "--accept-license") == 0 && i + 1 < argc) {
			if (g_n_accept >= DXR_MAX_ACCEPT || !dxr_acceptance_parse(argv[++i], &g_accept[g_n_accept])) {
				dxr_log(
				    "--accept-license takes <prerequisite name>=<64 hex digits of the licence text's "
				    "SHA-256>, at most %d times\n",
				    DXR_MAX_ACCEPT);
				return DXR_GET_USAGE;
			}
			g_n_accept++;
		} else if (strcmp(a, "--accepted-by") == 0 && i + 1 < argc) {
			g_accepted_by = argv[++i];
			if (strlen(g_accepted_by) > 256) {
				dxr_log("--accepted-by: at most 256 characters\n");
				return DXR_GET_USAGE;
			}
		} else if (strcmp(a, "--front-end") == 0 && i + 1 < argc) {
			g_front_end = argv[++i];
			const size_t fl = strlen(g_front_end);
			if (fl == 0 || fl > 32 || strspn(g_front_end, "abcdefghijklmnopqrstuvwxyz0123456789_-") != fl) {
				dxr_log("--front-end takes a word of a-z, 0-9, '_' or '-' (at most 32)\n");
				return DXR_GET_USAGE;
			}
		} else if (strcmp(a, "--no-start-service") == 0) {
			no_start = true;
		} else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
			usage();
			return DXR_GET_OK;
		} else if (a[0] == '-') {
			usage();
			return DXR_GET_USAGE;
		} else if (cmd == NULL) {
			cmd = a;
		} else if (n_ids < DXR_MAX_IDS) {
			ids[n_ids++] = a;
		} else {
			usage();
			return DXR_GET_USAGE;
		}
	}
	// Where the evidence of an acceptance cannot be kept, an acceptance given
	// on the command line counts for nothing: a prerequisite that names a
	// licence stays "needs acceptance" (exit 44, before any elevation).
	if (g_n_accept > 0 && !dxr_os_terms_supported()) {
		dxr_log("--accept-license: accepting a licence is supported on Windows only for now; ignored\n");
	}
	opts.n_accepted = dxr_os_terms_supported() ? g_n_accept : 0;
	arg = n_ids > 0 ? ids[0] : NULL;
	const bool many = n_ids > 1;
	if (many && (cmd == NULL || (strcmp(cmd, "install") != 0 && strcmp(cmd, "uninstall") != 0))) {
		usage();
		return DXR_GET_USAGE;
	}
	if (log_token != NULL) {
		g_log_channel = dxr_log_channel_open(log_token);
		if (g_log_channel == DXR_LOG_CHANNEL_NONE) {
			dxr_log("--log-pipe: no front end is listening on that pipe; logging to stderr only\n");
		}
	}
	// A build whose catalog root key was replaced for testing says so on every
	// run, before anything else, and reads a local catalog file only.
	const char *test_banner = dxr_test_root_key_banner();
	if (test_banner != NULL) {
		dxr_log(
		    "\n*** %s ***\n*** This dxr-get trusts a throwaway key instead of the DisplayXR catalog keys. "
		    "***\n\n",
		    test_banner);
	}
#ifndef _WIN32
	if (test_banner != NULL) {
		// A fixture names its local package and .sig as file:/// URLs: only here.
		dxr_core_allow_file_urls(true);
		dxr_http_allow_file_urls(true);
	}
#endif
	if (cmd == NULL) {
		usage();
		return DXR_GET_USAGE;
	}
	// The switches that weaken verification exist in a test-root-key build only.
	// In every other build the environment is not consulted for them.
	char why[200], ignored[200];
	if (!dxr_dev_switches_resolve(test_banner != NULL, no_verify, env_on("DXR_GET_DEV"),
	                              env_on("DXR_GET_ALLOW_UNSIGNED"), &g_dev, why, sizeof(why), ignored,
	                              sizeof(ignored))) {
		dxr_log("%s\n", why);
		return DXR_GET_USAGE;
	}
	if (ignored[0] != '\0') {
		dxr_log("%s\n", ignored);
	}
	no_verify = g_dev.no_verify_catalog;
	(void)yes; // installers pass --yes; the consent prompt is theirs, not ours
	if (strcmp(cmd, "ensure-for") == 0) {
		for_c = arg;
	}

	// The two verbs that work from receipts alone: no catalog, no network.
	if (strcmp(cmd, "uninstall") == 0) {
		if (arg == NULL) {
			usage();
			return DXR_GET_USAGE;
		}
		if (!many) {
			return cmd_uninstall(arg, json, no_start);
		}
		// Each on its own, in order. One that cannot be removed does not stop the rest.
		int first = DXR_GET_OK;
		g_multi_items = cJSON_CreateArray();
		for (int i = 0; i < n_ids; i++) {
			const int code = cmd_uninstall(ids[i], json, no_start);
			multi_note(ids[i], code, code == DXR_GET_OK ? "uninstalled" : "not_uninstalled", &first);
		}
		return multi_finish(json, first);
	}
	if (strcmp(cmd, "list") == 0 && installed_only) {
		return cmd_list_installed(json);
	}
	static const char *const known[] = {"plan",    "ensure-for", "fetch",    "install", "detect",
	                                    "catalog", "list",       "outdated", "terms",   "vendor-setup"};
	bool is_known = false;
	for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
		is_known = is_known || strcmp(cmd, known[i]) == 0;
	}
	if (!dxr_probe_verb_allowed(cmd, want_probe, no_probe)) {
		k_env.probe = NULL; // the item is detected from its cheap rules only
	}
	const bool plan_verb = strcmp(cmd, "plan") == 0 || strcmp(cmd, "ensure-for") == 0;
	const bool item_verb = strcmp(cmd, "fetch") == 0 || strcmp(cmd, "install") == 0 || strcmp(cmd, "terms") == 0 ||
	                       strcmp(cmd, "vendor-setup") == 0;
	// --default stands in for the item, on `plan` and `install` only.
	const bool default_ok = strcmp(cmd, "plan") == 0 || strcmp(cmd, "install") == 0;
	if (!is_known || (use_default && (!default_ok || for_c != NULL || arg != NULL)) ||
	    (!use_default && ((plan_verb && for_c == NULL) || (item_verb && arg == NULL)))) {
		usage();
		return DXR_GET_USAGE;
	}
	// Only for an item somebody named: never a set, and never a setup program's verb.
	if (opts.update_prereqs && (strcmp(cmd, "install") != 0 || use_default || opts.again)) {
		dxr_log("--update-prerequisites goes with install <item>, and not with --again\n");
		return DXR_GET_USAGE;
	}
	if (k_env.n_assume_abi > 0 && k_env.assume_runtime == NULL) {
		dxr_log("--assume-abi needs --assume-runtime\n");
		return DXR_GET_USAGE;
	}
	if (opts.again && (strcmp(cmd, "install") != 0 || use_default || many)) {
		dxr_log("--again goes with `install` and one item\n");
		return DXR_GET_USAGE;
	}
	const char *target = use_default ? "--default" : (plan_verb ? for_c : arg);

	if (test_banner != NULL && (catalog_where == NULL || ascii_iprefix(catalog_where, "http"))) {
		// It cannot verify the real catalog (it does not hold its keys), and it
		// must never be pointed at one by accident.
		dxr_log("this build reads a local test catalog only: pass --catalog <file>\n");
		return DXR_GET_USAGE;
	}
	struct dxr_catalog c;
	bool no_network = false;
	int r = catalog_where != NULL ? load_catalog(catalog_where, !no_verify, &c, &no_network)
	                              : load_default_catalog(!no_verify, &c);
	if (r != DXR_GET_OK) {
		if (r == DXR_GET_OFFLINE) {
			report_offline(cmd, target, json);
		}
		return r;
	}

	if (strcmp(cmd, "catalog") == 0) {
		char *s = cJSON_Print(c.doc);
		printf("%s\n", s);
		cJSON_free(s);
		r = DXR_GET_OK;
	} else if (strcmp(cmd, "detect") == 0) {
		r = cmd_detect(&c, json);
	} else if (strcmp(cmd, "terms") == 0) {
		r = cmd_terms(&c, arg, json);
	} else if (strcmp(cmd, "vendor-setup") == 0) {
		r = cmd_vendor_setup(&c, arg);
	} else if (strcmp(cmd, "list") == 0 || strcmp(cmd, "outdated") == 0) {
		dxr_os_vendor_sweep(); // a vendor's installer that was still held when its run ended
		// A runtime that is assumed, or must not be touched, is a fixed one.
		r = cmd_list(&c, strcmp(cmd, "outdated") == 0, json, opts.no_runtime || k_env.assume_runtime != NULL);
	} else if (plan_verb) {
		static struct dxr_plan p;
		char hint[200];
		if (use_default) {
			dxr_make_default_plan(&c, &k_env, &opts, &p);
		} else {
			dxr_make_plan(&c, &k_env, for_c, min_runtime, DXR_PLAN_ENSURE, &opts, &p);
		}
		if (strcmp(cmd, "plan") == 0) {
			if (json) {
				char *s = dxr_plan_json(&p);
				printf("%s\n", s);
				cJSON_free(s);
			} else {
				dxr_plan_text(&p, stdout);
			}
			// `plan` reports; only a range/ABI refusal changes its exit code,
			// so a caller can tell the user before it asks for consent.
			r = p.gate == DXR_GET_INCOMPATIBLE ? DXR_GET_INCOMPATIBLE : DXR_GET_OK;
			goto done;
		}
		// ensure-for
		dxr_plan_text(&p, stdout);
		if (p.gate == DXR_GET_INCOMPATIBLE) {
			dxr_log("not compatible: %s\n", p.gate_reason);
			r = DXR_GET_INCOMPATIBLE;
			goto done;
		}
		if (p.needs_acceptance > 0) {
			for (int i = 0; i < p.n_prereqs; i++) {
				if (p.prereqs[i].needs_acceptance) {
					log_needs_acceptance(NULL, &p.prereqs[i]);
				}
			}
			r = DXR_GET_NEEDS_ACCEPTANCE;
			goto done;
		}
		if (p.todo > 0 && !is_admin()) {
			dxr_log("installing needs an elevated process\n");
			r = DXR_GET_NEEDS_ADMIN;
			goto done;
		}
		if (p.gate == DXR_GET_NOT_FETCHABLE) {
			// What the caller needs can't be had: say so, and don't install a
			// plug-in for a runtime that isn't there.
			dxr_log("not fetchable: %s\n", p.gate_reason);
			r = DXR_GET_NOT_FETCHABLE;
			goto done;
		}
		// Detected items left out for a licence do not fail what the caller
		// asked for (exit 0), but are never left out silently: said here, and
		// listed in `plan --json` as `left_out_for_acceptance`.
		for (int i = 0; i < p.n; i++) {
			if (p.steps[i].left_for_acceptance) {
				dxr_log("left out: %s (detected on this machine) -- %s\n", p.steps[i].label,
				        p.steps[i].reason);
			}
		}
		if (p.todo == 0) {
			r = DXR_GET_OK;
			goto done;
		}
		(void)snprintf(hint, sizeof(hint), "dxr-get ensure-for %s", for_c);
		r = execute_plan(&c, &p, no_start, hint);
	} else if (strcmp(cmd, "install") == 0) {
		if (!many) {
			r = install_one(&c, use_default ? NULL : arg, min_runtime, &opts, json, no_start, false, NULL);
			goto done;
		}
		// Each on its own, in order: its own plan (made after the items before
		// it were installed, so skip-if-current sees them), its own verdict,
		// its own receipt. One that cannot be installed does not stop the rest.
		int first = DXR_GET_OK;
		g_multi_items = cJSON_CreateArray();
		for (int i = 0; i < n_ids; i++) {
			const char *word = "";
			const int code = install_one(&c, ids[i], min_runtime, &opts, json, no_start, true, &word);
			multi_note(ids[i], code, word, &first);
		}
		r = multi_finish(json, first);
	} else { // fetch
		const cJSON *item = dxr_item_find(&c, arg);
		if (item == NULL) {
			dxr_log("%s: nothing fetchable in the catalog\n", arg);
			r = DXR_GET_NOT_FETCHABLE;
			goto done;
		}
		dxr_pchar wout[DXR_PATH_MAX], path[DXR_PATH_MAX];
		if (out_dir && !dxr_os_out_dir(out_dir, wout, DXR_PATH_MAX)) {
			dxr_log("--out: cannot use %s\n", out_dir);
			r = DXR_GET_DOWNLOAD;
			goto done;
		}
		r = fetch_asset(&c, item, dxr_item_asset(item), arg, path, DXR_PATH_MAX, out_dir ? wout : NULL,
		                g_dev.allow_unsigned);
		if (r == DXR_GET_OK) {
			printf(DXR_PF "\n", path);
		}
	}
done:
	dxr_catalog_free(&c);
	return r;
}
