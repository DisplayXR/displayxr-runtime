// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  `displayxr-cli report`: redaction, log selection, the size budget and
 *         the zip writer. Pure code: no operating-system calls (cli_report.h).
 * @ingroup targets_cli
 */

#include "cli_report.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>


/*
 *
 * A growable buffer.
 *
 */

struct buf
{
	char *p;
	size_t len, cap;
	bool oom;
};

static void
buf_put(struct buf *b, const char *s, size_t n)
{
	if (b->oom) {
		return;
	}
	if (b->len + n + 1 > b->cap) {
		size_t cap = b->cap == 0 ? 256 : b->cap;
		while (b->len + n + 1 > cap) {
			cap *= 2;
		}
		char *p = realloc(b->p, cap);
		if (p == NULL) {
			b->oom = true;
			return;
		}
		b->p = p;
		b->cap = cap;
	}
	memcpy(b->p + b->len, s, n);
	b->len += n;
	b->p[b->len] = '\0';
}

static void
buf_puts(struct buf *b, const char *s)
{
	buf_put(b, s, strlen(s));
}


/*
 *
 * Redaction.
 *
 */

static bool
is_word(char c)
{
	return isalnum((unsigned char)c) || c == '_';
}

static bool
is_ident(char c)
{
	return isalnum((unsigned char)c) || c == '_' || c == '-';
}

//! Ends a secret's value: never consumed, so a JSON string stays a JSON string.
static bool
is_value_delim(char c)
{
	return c == '\0' || isspace((unsigned char)c) || c == '"' || c == '\'' || c == ',' || c == ';' || c == '&' ||
	       c == ')' || c == '}' || c == ']' || c == '<' || c == '>' || c == '\\' || c == '`';
}

static bool
is_b64hex(char c)
{
	return isalnum((unsigned char)c) || c == '+' || c == '/' || c == '=';
}

//! Case-insensitive: does @p s (with @p avail bytes) start with @p pat?
static bool
starts_ci(const char *s, size_t avail, const char *pat, size_t plen)
{
	if (plen == 0 || plen > avail) {
		return false;
	}
	for (size_t i = 0; i < plen; i++) {
		if (tolower((unsigned char)s[i]) != tolower((unsigned char)pat[i])) {
			return false;
		}
	}
	return true;
}

static bool
ends_with_ci(const char *s, size_t n, const char *suffix)
{
	size_t m = strlen(suffix);
	return m <= n && starts_ci(s + n - m, m, suffix, m);
}

//! Identifiers whose value is a secret whatever it looks like.
static const char *const k_strong_suffixes[] = {
    "token",       "secret",      "password",    "passwd",      "apikey",      "api_key",    "api-key",
    "licence_key", "license_key", "licencekey",  "licensekey",  "private_key", "access_key", "authorization",
    "credential",  "credentials", "session_key", "signing_key", "client_key",
};

//! Identifiers whose value is masked only when it looks like key material (a long base64/hex run).
static const char *const k_weak_suffixes[] = {"key", "licence", "license", "activation", "serial_key"};

enum secret_kind
{
	SECRET_NONE = 0,
	SECRET_STRONG,
	SECRET_WEAK,
};

static enum secret_kind
classify_ident(const char *id, size_t n)
{
	for (size_t i = 0; i < sizeof(k_strong_suffixes) / sizeof(k_strong_suffixes[0]); i++) {
		if (ends_with_ci(id, n, k_strong_suffixes[i])) {
			return SECRET_STRONG;
		}
	}
	for (size_t i = 0; i < sizeof(k_weak_suffixes) / sizeof(k_weak_suffixes[0]); i++) {
		if (ends_with_ci(id, n, k_weak_suffixes[i])) {
			return SECRET_WEAK;
		}
	}
	return SECRET_NONE;
}

/*!
 * At a word start @p i: `<ident><sep><value>` with a secret identifier. Returns
 * the bytes consumed (and appends the redacted form), or 0 when it is not one.
 */
static size_t
try_secret(struct buf *b, const char *s, size_t len, size_t i)
{
	size_t j = i;
	while (j < len && is_ident(s[j])) {
		j++;
	}
	const size_t id_len = j - i;
	if (id_len < 3) {
		return 0;
	}

	// `Bearer <token>` / `Basic <token>`.
	const bool bearer = (id_len == 6 && starts_ci(s + i, len - i, "bearer", 6)) ||
	                    (id_len == 5 && starts_ci(s + i, len - i, "basic", 5));
	enum secret_kind kind = bearer ? SECRET_STRONG : classify_ident(s + i, id_len);
	if (kind == SECRET_NONE) {
		return 0;
	}

	size_t k = j;
	if (bearer) {
		if (k >= len || s[k] != ' ') {
			return 0;
		}
		while (k < len && s[k] == ' ') {
			k++;
		}
	} else {
		// optional closing quote of a JSON / quoted key (also an escaped one: \")
		if (k + 1 < len && s[k] == '\\' && s[k + 1] == '"') {
			k += 2;
		} else if (k < len && (s[k] == '"' || s[k] == '\'')) {
			k++;
		}
		while (k < len && (s[k] == ' ' || s[k] == '\t')) {
			k++;
		}
		if (k >= len || (s[k] != '=' && s[k] != ':')) {
			return 0;
		}
		k++;
		while (k < len && (s[k] == ' ' || s[k] == '\t')) {
			k++;
		}
		// an opening quote of the value (also an escaped one)
		if (k + 1 < len && s[k] == '\\' && s[k + 1] == '"') {
			k += 2;
		} else if (k < len && (s[k] == '"' || s[k] == '\'')) {
			k++;
		}
		// `Authorization: Bearer <token>`: keep the scheme word, mask what follows.
		if (kind == SECRET_STRONG &&
		    (starts_ci(s + k, len - k, "bearer ", 7) || starts_ci(s + k, len - k, "basic ", 6))) {
			while (k < len && s[k] != ' ') {
				k++;
			}
			while (k < len && s[k] == ' ') {
				k++;
			}
		}
	}

	size_t v = k;
	while (v < len && !is_value_delim(s[v])) {
		v++;
	}
	const size_t vlen = v - k;
	bool mask = false;
	if (kind == SECRET_STRONG) {
		mask = vlen >= (bearer ? 16u : 6u);
	} else {
		// Key material: one base64/hex run of 20+ characters and nothing else.
		mask = vlen >= 20;
		for (size_t q = k; mask && q < v; q++) {
			if (!is_b64hex(s[q])) {
				mask = false;
			}
		}
	}
	if (!mask) {
		return 0;
	}
	buf_put(b, s + i, k - i);
	buf_puts(b, CLI_REPORT_REDACTED);
	return v - i;
}

//! Bare well-known token shapes at a word start. Returns the bytes consumed, or 0.
static size_t
try_token_shape(struct buf *b, const char *s, size_t len, size_t i)
{
	static const struct
	{
		const char *prefix;
		size_t min_run; // characters after the prefix
		bool dots;      // a JWT: dots allowed, and needs two
	} shapes[] = {
	    {"eyJ", 24, true},      {"ghp_", 20, false},  {"gho_", 20, false},        {"ghu_", 20, false},
	    {"ghs_", 20, false},    {"ghr_", 20, false},  {"github_pat_", 20, false}, {"xoxb-", 10, false},
	    {"xoxp-", 10, false},   {"xoxa-", 10, false}, {"xoxs-", 10, false},       {"xoxr-", 10, false},
	    {"sk-ant-", 20, false}, {"AKIA", 16, false},
	};
	for (size_t t = 0; t < sizeof(shapes) / sizeof(shapes[0]); t++) {
		const size_t plen = strlen(shapes[t].prefix);
		if (plen > len - i || memcmp(s + i, shapes[t].prefix, plen) != 0) {
			continue;
		}
		size_t v = i + plen;
		int dots = 0;
		while (v < len && (is_ident(s[v]) || (shapes[t].dots && s[v] == '.'))) {
			dots += s[v] == '.';
			v++;
		}
		if (v - i - plen < shapes[t].min_run || (shapes[t].dots && dots < 2)) {
			continue;
		}
		if (v < len && is_word(s[v])) {
			continue;
		}
		buf_puts(b, CLI_REPORT_REDACTED);
		return v - i;
	}
	return 0;
}

#define MAX_VARIANTS (CLI_REPORT_REDACT_MAX_PATHS * 3)

struct variant
{
	char *text;
	size_t len;
};

//! A path in the forms it can appear in: as is, JSON-escaped (`\` doubled), with forward slashes.
static int
make_variants(const struct cli_report_redact *r, struct variant *out)
{
	int n = 0;
	for (int p = 0; p < CLI_REPORT_REDACT_MAX_PATHS; p++) {
		const char *path = r->profile_paths[p];
		if (path == NULL || strlen(path) < 4) {
			continue;
		}
		size_t pl = strlen(path);
		// strip a trailing separator: the profile is matched as a prefix
		while (pl > 1 && (path[pl - 1] == '\\' || path[pl - 1] == '/')) {
			pl--;
		}
		for (int form = 0; form < 3; form++) {
			char *t = malloc(pl * 2 + 1);
			if (t == NULL) {
				continue;
			}
			size_t o = 0;
			for (size_t c = 0; c < pl; c++) {
				if (path[c] == '\\' && form == 1) {
					t[o++] = '\\';
					t[o++] = '\\';
				} else if (path[c] == '\\' && form == 2) {
					t[o++] = '/';
				} else {
					t[o++] = path[c];
				}
			}
			t[o] = '\0';
			bool dup = false;
			for (int d = 0; d < n; d++) {
				if (out[d].len == o && memcmp(out[d].text, t, o) == 0) {
					dup = true;
				}
			}
			if (dup) {
				free(t);
				continue;
			}
			out[n].text = t;
			out[n].len = o;
			n++;
		}
	}
	// Longest first, so a longer spelling wins over a prefix of it.
	for (int a = 0; a < n; a++) {
		for (int c = a + 1; c < n; c++) {
			if (out[c].len > out[a].len) {
				struct variant tmp = out[a];
				out[a] = out[c];
				out[c] = tmp;
			}
		}
	}
	return n;
}

//! A name (user, host) standing as a word at @p i.
static bool
word_at(const char *s, size_t len, size_t i, const char *name)
{
	if (name == NULL) {
		return false;
	}
	const size_t n = strlen(name);
	if (n < 2 || !starts_ci(s + i, len - i, name, n)) {
		return false;
	}
	if (i > 0 && is_word(s[i - 1])) {
		return false;
	}
	return i + n >= len || !is_word(s[i + n]);
}

char *
cli_report_redact_text(const struct cli_report_redact *r, const char *in, size_t len, size_t *out_len)
{
	struct buf b = {0};
	struct variant vars[MAX_VARIANTS];
	const int nv = make_variants(r, vars);
	const size_t user_len = r->user != NULL ? strlen(r->user) : 0;
	const size_t host_len = r->host != NULL ? strlen(r->host) : 0;

	buf_put(&b, "", 0); // a valid empty string even for empty input
	size_t i = 0;
	while (i < len && !b.oom) {
		bool done = false;
		for (int v = 0; v < nv && !done; v++) {
			if (starts_ci(in + i, len - i, vars[v].text, vars[v].len)) {
				const size_t e = i + vars[v].len;
				// a prefix of a longer name (C:\Users\dav vs C:\Users\david) is not the profile
				if (e < len &&
				    (isalnum((unsigned char)in[e]) || in[e] == '_' || in[e] == '.' || in[e] == '-')) {
					continue;
				}
				buf_puts(&b, "%USERPROFILE%");
				i = e;
				done = true;
			}
		}
		if (done) {
			continue;
		}
		if (word_at(in, len, i, r->user)) {
			buf_puts(&b, "<user>");
			i += user_len;
			continue;
		}
		if (word_at(in, len, i, r->host)) {
			buf_puts(&b, "<host>");
			i += host_len;
			continue;
		}
		if (i == 0 || !is_word(in[i - 1])) {
			size_t used = try_token_shape(&b, in, len, i);
			if (used == 0 && (i == 0 || !is_ident(in[i - 1]))) {
				used = try_secret(&b, in, len, i);
			}
			if (used > 0) {
				i += used;
				continue;
			}
		}
		buf_put(&b, in + i, 1);
		i++;
	}
	for (int v = 0; v < nv; v++) {
		free(vars[v].text);
	}
	if (b.oom) {
		free(b.p);
		return NULL;
	}
	if (out_len != NULL) {
		*out_len = b.len;
	}
	return b.p;
}


/*
 *
 * Logs.
 *
 */

const char *
cli_report_log_kind_str(enum cli_report_log_kind k)
{
	switch (k) {
	case CLI_REPORT_LOG_SERVICE: return "service";
	case CLI_REPORT_LOG_BROWSER: return "browser";
	case CLI_REPORT_LOG_SHELL: return "workspace_controller";
	case CLI_REPORT_LOG_HOST_STDERR: return "host_stderr";
	case CLI_REPORT_LOG_SELF: return "cli";
	case CLI_REPORT_LOG_OTHER: return "app";
	default: return "none";
	}
}

static void
copy_lower(char *out, size_t cap, const char *s, size_t n)
{
	if (cap == 0) {
		return;
	}
	size_t o = 0;
	for (size_t i = 0; i < n && o + 1 < cap; i++) {
		out[o++] = (char)tolower((unsigned char)s[i]);
	}
	out[o] = '\0';
}

static enum cli_report_log_kind
kind_of_exe(const char *exe_lower)
{
	char e[128];
	snprintf(e, sizeof(e), "%s", exe_lower);
	const size_t n = strlen(e);
	if (n > 4 && strcmp(e + n - 4, ".exe") == 0) {
		e[n - 4] = '\0';
	}
	if (strncmp(e, "displayxr-service", 17) == 0) {
		return CLI_REPORT_LOG_SERVICE;
	}
	if (strcmp(e, "chrome") == 0 || strcmp(e, "displayxr-browser") == 0) {
		return CLI_REPORT_LOG_BROWSER;
	}
	if (strncmp(e, "displayxr-shell", 15) == 0) {
		return CLI_REPORT_LOG_SHELL;
	}
	if (strcmp(e, "displayxr-cli") == 0) {
		return CLI_REPORT_LOG_SELF;
	}
	return CLI_REPORT_LOG_OTHER;
}

enum cli_report_log_kind
cli_report_log_classify(const char *file_name, char *exe, size_t exe_cap)
{
	if (exe != NULL && exe_cap > 0) {
		exe[0] = '\0';
	}
	if (file_name == NULL) {
		return CLI_REPORT_LOG_NONE;
	}
	const size_t n = strlen(file_name);

	// A satellite host's stdout / stderr (#2975, conv_host_proxy.c px_prepare_log):
	// DisplayXR_<host>.stderr.log, rotated past its cap to DisplayXR_<host>.stderr.log.1.
	// The .1 is kept too: it holds the earlier starts of a crash loop.
	if (starts_ci(file_name, n, "DisplayXR_", 10)) {
		size_t suffix = 0;
		if (ends_with_ci(file_name, n, ".stderr.log")) {
			suffix = 11;
		} else if (ends_with_ci(file_name, n, ".stderr.log.1")) {
			suffix = 13;
		}
		if (suffix != 0) {
			if (n <= 10 + suffix) {
				return CLI_REPORT_LOG_NONE;
			}
			if (exe != NULL && exe_cap > 0) {
				const size_t len = n - 10 - suffix;
				const size_t m = len < exe_cap - 1 ? len : exe_cap - 1;
				memcpy(exe, file_name + 10, m);
				exe[m] = '\0';
			}
			return CLI_REPORT_LOG_HOST_STDERR;
		}
	}

	if (n < 5 || !ends_with_ci(file_name, n, ".log")) {
		return CLI_REPORT_LOG_NONE;
	}
	char lower[128];

	// Windows: DisplayXR_<exe>.<pid>_<YYYY-MM-DD_HH-MM-SS>.log (u_file_logging.c).
	if (starts_ci(file_name, n, "DisplayXR_", 10)) {
		const char *rest = file_name + 10;
		const size_t rn = n - 10 - 4;
		// The last ".<digits>_<digit>" is where the pid starts (the exe may contain dots).
		size_t cut = rn;
		for (size_t i = 0; i < rn; i++) {
			if (rest[i] != '.') {
				continue;
			}
			size_t d = i + 1;
			while (d < rn && isdigit((unsigned char)rest[d])) {
				d++;
			}
			if (d > i + 1 && d + 1 < rn && rest[d] == '_' && isdigit((unsigned char)rest[d + 1])) {
				cut = i;
			}
		}
		if (cut == 0 || cut == rn) {
			return CLI_REPORT_LOG_NONE;
		}
		if (exe != NULL && exe_cap > 0) {
			const size_t m = cut < exe_cap - 1 ? cut : exe_cap - 1;
			memcpy(exe, rest, m);
			exe[m] = '\0';
		}
		copy_lower(lower, sizeof(lower), rest, cut);
		return kind_of_exe(lower);
	}

	// POSIX: the service LaunchAgent / unit logs (displayxr-service.err.log, ...).
	if (starts_ci(file_name, n, "displayxr", 9)) {
		size_t cut = n - 4;
		if (exe != NULL && exe_cap > 0) {
			const size_t m = cut < exe_cap - 1 ? cut : exe_cap - 1;
			memcpy(exe, file_name, m);
			exe[m] = '\0';
		}
		copy_lower(lower, sizeof(lower), file_name, cut);
		return kind_of_exe(lower);
	}
	return CLI_REPORT_LOG_NONE;
}

static int
cmp_newest_first(const void *a, const void *b)
{
	const struct cli_report_log *x = a, *y = b;
	if (x->mtime != y->mtime) {
		return x->mtime > y->mtime ? -1 : 1;
	}
	return strcmp(x->name, y->name);
}

int
cli_report_select_logs(struct cli_report_log *logs, int n)
{
	if (logs == NULL || n <= 0) {
		return 0;
	}
	qsort(logs, (size_t)n, sizeof(*logs), cmp_newest_first);
	int kept[CLI_REPORT_LOG_SELF + 1] = {0};
	const int limit[CLI_REPORT_LOG_SELF + 1] = {
	    [CLI_REPORT_LOG_NONE] = 0,
	    [CLI_REPORT_LOG_OTHER] = CLI_REPORT_KEEP_OTHER,
	    [CLI_REPORT_LOG_SERVICE] = CLI_REPORT_KEEP_SERVICE,
	    [CLI_REPORT_LOG_BROWSER] = CLI_REPORT_KEEP_BROWSER,
	    [CLI_REPORT_LOG_SHELL] = CLI_REPORT_KEEP_SHELL,
	    [CLI_REPORT_LOG_HOST_STDERR] = CLI_REPORT_KEEP_HOST_STDERR,
	    [CLI_REPORT_LOG_SELF] = 0,
	};
	int out = 0;
	for (int i = 0; i < n; i++) {
		const int k = (int)logs[i].kind;
		if (k < 0 || k > CLI_REPORT_LOG_SELF || kept[k] >= limit[k]) {
			continue;
		}
		kept[k]++;
		if (out != i) {
			logs[out] = logs[i];
		}
		out++;
	}
	return out;
}

size_t
cli_report_tail_offset(const char *text, size_t len, int max_lines, size_t max_bytes)
{
	if (text == NULL || len == 0) {
		return 0;
	}
	size_t end = len;
	if (text[end - 1] == '\n') {
		end--; // the final newline ends the last line; it does not start an empty one
	}
	size_t off = 0;
	int lines = 0;
	for (size_t i = end; i > 0; i--) {
		if (text[i - 1] == '\n') {
			lines++;
			if (lines >= max_lines) {
				off = i;
				break;
			}
		}
	}
	if (max_bytes > 0 && len - off > max_bytes) {
		off = len - max_bytes;
		// start at a line when there is one in the window
		for (size_t i = off; i < len && text[off - 1] != '\n'; i++) {
			if (text[i] == '\n') {
				if (i + 1 < len) {
					off = i + 1;
				}
				break;
			}
		}
	}
	return off;
}

uint64_t
cli_report_plan_budget(const uint64_t *sizes, int n, uint64_t budget, uint64_t *keep)
{
	uint64_t left = budget;
	for (int i = 0; i < n; i++) {
		const uint64_t k = sizes[i] < left ? sizes[i] : left;
		keep[i] = k;
		left -= k;
	}
	return budget - left;
}

uint64_t
cli_report_plan_budget_reserved(
    const uint64_t *sizes, const bool *reserved, int n, uint64_t budget, uint64_t reserve, uint64_t *keep)
{
	uint64_t left = reserve < budget ? reserve : budget;
	const uint64_t first = left;
	for (int i = 0; i < n; i++) {
		if (reserved[i]) {
			const uint64_t k = sizes[i] < left ? sizes[i] : left;
			keep[i] = k;
			left -= k;
		}
	}
	left = budget - (first - left);
	for (int i = 0; i < n; i++) {
		if (!reserved[i]) {
			const uint64_t k = sizes[i] < left ? sizes[i] : left;
			keep[i] = k;
			left -= k;
		}
	}
	return budget - left;
}


/*
 *
 * Zip.
 *
 */

uint32_t
cli_report_crc32(uint32_t crc, const void *data, size_t len)
{
	static uint32_t table[256];
	static bool have = false;
	if (!have) {
		for (uint32_t i = 0; i < 256; i++) {
			uint32_t c = i;
			for (int k = 0; k < 8; k++) {
				c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
			}
			table[i] = c;
		}
		have = true;
	}
	const unsigned char *p = data;
	crc = ~crc;
	for (size_t i = 0; i < len; i++) {
		crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
	}
	return ~crc;
}

//! Days since 1970-01-01 to a civil date (H. Hinnant's algorithm).
static void
civil_from_days(int64_t z, int *y, unsigned *m, unsigned *d)
{
	z += 719468;
	const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	const unsigned doe = (unsigned)(z - era * 146097);
	const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	const int64_t yy = (int64_t)yoe + era * 400;
	const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const unsigned mp = (5 * doy + 2) / 153;
	*d = doy - (153 * mp + 2) / 5 + 1;
	*m = mp < 10 ? mp + 3 : mp - 9;
	*y = (int)(yy + (*m <= 2));
}

static void
split_time(int64_t t, int *y, unsigned *mo, unsigned *d, unsigned *h, unsigned *mi, unsigned *s)
{
	int64_t days = t / 86400;
	int64_t rem = t % 86400;
	if (rem < 0) {
		rem += 86400;
		days--;
	}
	civil_from_days(days, y, mo, d);
	*h = (unsigned)(rem / 3600);
	*mi = (unsigned)(rem % 3600 / 60);
	*s = (unsigned)(rem % 60);
}

void
cli_report_iso8601(int64_t t, char *out, size_t cap)
{
	int y;
	unsigned mo, d, h, mi, s;
	split_time(t, &y, &mo, &d, &h, &mi, &s);
	snprintf(out, cap, "%04d-%02u-%02uT%02u:%02u:%02uZ", y, mo, d, h, mi, s);
}

static void
put16(struct cli_report_zip *z, uint16_t v)
{
	unsigned char b[2] = {(unsigned char)(v & 0xFF), (unsigned char)(v >> 8)};
	if (fwrite(b, 1, 2, z->f) != 2) {
		z->failed = true;
	}
}

static void
put32(struct cli_report_zip *z, uint32_t v)
{
	put16(z, (uint16_t)(v & 0xFFFF));
	put16(z, (uint16_t)(v >> 16));
}

void
cli_report_zip_begin(struct cli_report_zip *z, FILE *f, int64_t unix_time)
{
	memset(z, 0, sizeof(*z));
	z->f = f;
	int y;
	unsigned mo, d, h, mi, s;
	split_time(unix_time, &y, &mo, &d, &h, &mi, &s);
	if (y < 1980) {
		y = 1980, mo = 1, d = 1;
	}
	z->dos_time = (uint16_t)((h << 11) | (mi << 5) | (s / 2));
	z->dos_date = (uint16_t)(((unsigned)(y - 1980) << 9) | (mo << 5) | d);
	z->failed = f == NULL;
}

bool
cli_report_zip_add(struct cli_report_zip *z, const char *name, const void *data, size_t len)
{
	if (z->failed || z->count >= CLI_REPORT_ZIP_MAX_ENTRIES || len > 0xFFFFFFF0u) {
		return false;
	}
	struct cli_report_zip_entry *e = &z->entries[z->count];
	snprintf(e->name, sizeof(e->name), "%s", name);
	e->crc = cli_report_crc32(0, data, len);
	e->size = (uint32_t)len;
	e->offset = z->written;
	const uint16_t nlen = (uint16_t)strlen(e->name);

	put32(z, 0x04034b50u);
	put16(z, 20);     // version needed
	put16(z, 0x0800); // UTF-8 names
	put16(z, 0);      // stored
	put16(z, z->dos_time);
	put16(z, z->dos_date);
	put32(z, e->crc);
	put32(z, e->size);
	put32(z, e->size);
	put16(z, nlen);
	put16(z, 0);
	if (fwrite(e->name, 1, nlen, z->f) != nlen || (len > 0 && fwrite(data, 1, len, z->f) != len)) {
		z->failed = true;
	}
	z->written += 30u + nlen + (uint32_t)len;
	if (z->failed) {
		return false;
	}
	z->count++;
	return true;
}

bool
cli_report_zip_end(struct cli_report_zip *z)
{
	if (z->f == NULL) {
		return false;
	}
	const uint32_t cd_offset = z->written;
	uint32_t cd_size = 0;
	for (int i = 0; i < z->count; i++) {
		const struct cli_report_zip_entry *e = &z->entries[i];
		const uint16_t nlen = (uint16_t)strlen(e->name);
		put32(z, 0x02014b50u);
		put16(z, 20); // made by (MS-DOS / FAT attributes)
		put16(z, 20); // needed
		put16(z, 0x0800);
		put16(z, 0);
		put16(z, z->dos_time);
		put16(z, z->dos_date);
		put32(z, e->crc);
		put32(z, e->size);
		put32(z, e->size);
		put16(z, nlen);
		put16(z, 0); // extra
		put16(z, 0); // comment
		put16(z, 0); // disk
		put16(z, 0); // internal attributes
		put32(z, 0); // external attributes
		put32(z, e->offset);
		if (fwrite(e->name, 1, nlen, z->f) != nlen) {
			z->failed = true;
		}
		cd_size += 46u + nlen;
	}
	put32(z, 0x06054b50u);
	put16(z, 0);
	put16(z, 0);
	put16(z, (uint16_t)z->count);
	put16(z, (uint16_t)z->count);
	put32(z, cd_size);
	put32(z, cd_offset);
	put16(z, 0);
	if (fflush(z->f) != 0) {
		z->failed = true;
	}
	return !z->failed;
}
