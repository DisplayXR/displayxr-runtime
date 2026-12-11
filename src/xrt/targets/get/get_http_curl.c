// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get HTTP, POSIX half: libcurl (libcurl.so.4, the same package
 *         name on every supported Ubuntu release). The policy is the Windows
 *         half's (get_http_win.c): https only, redirects followed but never to
 *         plain http, Range resume, four attempts with 1 s / 4 s / 15 s between
 *         them on transport errors, 408 and 5xx, none on another 4xx.
 *
 * The proxy is libcurl's: the `https_proxy` / `no_proxy` environment of the
 * process (an engine started through pkexec has a clean environment, so none).
 */

#include "get.h"
#include "get_store_posix.h"

#include <curl/curl.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define UA "DisplayXR-Get/1.0"
#define ATTEMPTS 4
static const unsigned k_backoff_ms[] = {1000, 4000, 15000};

static bool g_allow_file = false;

void
dxr_http_allow_file_urls(bool allow)
{
	g_allow_file = allow;
}

static void
nap_ms(unsigned ms)
{
	struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
	while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
	}
}

static bool
retryable(int status)
{
	return status < 0 || status == 408 || status >= 500;
}

static bool
is_file_url(const char *url)
{
	return g_allow_file && strncmp(url, "file:///", 8) == 0;
}

static void
common_opts(CURL *h, const char *url)
{
	(void)curl_easy_setopt(h, CURLOPT_URL, url);
	(void)curl_easy_setopt(h, CURLOPT_USERAGENT, UA);
	(void)curl_easy_setopt(h, CURLOPT_FOLLOWLOCATION, 1L);
	(void)curl_easy_setopt(h, CURLOPT_MAXREDIRS, 10L);
	// Only HTTPS, for the first request and every redirect. The catalog's
	// integrity rests on its signature and every payload's on its hash and
	// signature, but there is no reason to allow a downgrade either.
#if LIBCURL_VERSION_NUM >= 0x075500 // 7.85.0
	(void)curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "https");
	(void)curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#else
	(void)curl_easy_setopt(h, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
	(void)curl_easy_setopt(h, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
#endif
	(void)curl_easy_setopt(h, CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_2);
	(void)curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 1L);
	(void)curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, 2L);
	// The Windows half's bounds: 15 s to connect; a transfer that moves no
	// byte for 60 s is a transport failure (WinHTTP's receive timeout).
	(void)curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 15L);
	(void)curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
	(void)curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, 60L);
	(void)curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
}

//! Refuse anything that is not https before libcurl sees it (and a file:// URL outside a test build).
static bool
url_allowed(const char *url)
{
	if (strncmp(url, "https://", 8) == 0 || is_file_url(url)) {
		return true;
	}
	dxr_log("refusing non-HTTPS URL: %s\n", url);
	return false;
}

/*
 * Test-root-key builds only: a fixture's local package and its .sig.
 */

static FILE *
open_file_url(const char *url)
{
	return fopen(url + 7, "rb"); // "file://" + "/abs/path"
}

/*
 * Into memory.
 */

struct membuf
{
	char *buf;
	size_t len, cap, max;
	bool over;
};

static size_t
mem_write(char *data, size_t size, size_t nmemb, void *ud)
{
	struct membuf *m = (struct membuf *)ud;
	const size_t n = size * nmemb;
	if (m->len + n > m->max) {
		m->over = true;
		return 0; // aborts the transfer
	}
	if (m->len + n + 1 > m->cap) {
		size_t cap = m->cap != 0 ? m->cap : 64 * 1024;
		while (m->len + n + 1 > cap) {
			cap *= 2;
		}
		char *nb = (char *)realloc(m->buf, cap);
		if (nb == NULL) {
			return 0;
		}
		m->buf = nb;
		m->cap = cap;
	}
	memcpy(m->buf + m->len, data, n);
	m->len += n;
	m->buf[m->len] = '\0';
	return n;
}

int
dxr_http_get_mem(const char *url, char **out, size_t *out_len, size_t max_len)
{
	*out = NULL;
	*out_len = 0;
	if (!url_allowed(url)) {
		return -1;
	}
	if (is_file_url(url)) {
		FILE *f = open_file_url(url);
		if (f == NULL) {
			return 404;
		}
		struct membuf m = {NULL, 0, 0, max_len, false};
		char chunk[4096];
		size_t got;
		while ((got = fread(chunk, 1, sizeof(chunk), f)) > 0 && mem_write(chunk, 1, got, &m) == got) {
		}
		fclose(f);
		if (m.over || m.buf == NULL) {
			free(m.buf);
			return m.over ? -1 : 404;
		}
		*out = m.buf;
		*out_len = m.len;
		return 200;
	}
	int status = -1;
	for (int attempt = 0; attempt < ATTEMPTS; attempt++) {
		if (attempt > 0) {
			nap_ms(k_backoff_ms[attempt - 1]);
		}
		CURL *h = curl_easy_init();
		if (h == NULL) {
			return -1;
		}
		struct membuf m = {NULL, 0, 0, max_len, false};
		struct curl_slist *hdr = curl_slist_append(NULL, "Cache-Control: no-cache");
		common_opts(h, url);
		(void)curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
		(void)curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, mem_write);
		(void)curl_easy_setopt(h, CURLOPT_WRITEDATA, &m);
		// The whole document within a bound, like WinHTTP's per-request timeouts.
		(void)curl_easy_setopt(h, CURLOPT_TIMEOUT, 120L);
		const CURLcode rc = curl_easy_perform(h);
		long code = 0;
		(void)curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &code);
		curl_easy_cleanup(h);
		curl_slist_free_all(hdr);
		status = rc == CURLE_OK ? (int)code : -1;
		if (status == 200 && !m.over) {
			if (m.buf == NULL) {
				m.buf = (char *)calloc(1, 1);
			}
			*out = m.buf;
			*out_len = m.len;
			return 200;
		}
		free(m.buf);
		if (m.over) {
			return -1;
		}
		if (!retryable(status)) {
			return status;
		}
		dxr_log("  %s: %s, retrying\n", url, status < 0 ? "network error" : "server error");
	}
	return status;
}

/*
 * Into a file, resuming.
 */

struct filedl
{
	const char *path;
	FILE *f;
	uint64_t have;   //!< bytes on disk before this request
	uint64_t expect; //!< the asset's size
	uint64_t written;
	uint64_t last_pct;
	long range_start; //!< the final response's Content-Range start, -1 when none
	bool restart;     //!< the server answered a range request with another range
	bool fail;
};

static size_t
file_header(char *data, size_t size, size_t nmemb, void *ud)
{
	struct filedl *d = (struct filedl *)ud;
	const size_t n = size * nmemb;
	if (n >= 5 && strncmp(data, "HTTP/", 5) == 0) {
		d->range_start = -1; // a new response (after a redirect): forget the last one's headers
	} else if (n > 14 && strncasecmp(data, "Content-Range:", 14) == 0) {
		unsigned long long start = 0;
		if (sscanf(data + 14, " bytes %llu-", &start) == 1) {
			d->range_start = (long)start;
		}
	}
	return n;
}

//! Append a piece of the body to the open file, within the asset's size.
static size_t
file_write(char *data, size_t size, size_t nmemb, struct filedl *d)
{
	const size_t n = size * nmemb;
	if (d->written + n > d->expect) {
		d->fail = true;
		return 0;
	}
	if (fwrite(data, 1, n, d->f) != n) {
		d->fail = true;
		return 0;
	}
	d->written += n;
	const uint64_t pct = d->expect ? d->written * 100 / d->expect : 0;
	if (pct >= d->last_pct + 10) {
		d->last_pct = pct - pct % 10;
		dxr_log("  %llu%%\n", (unsigned long long)d->last_pct);
	}
	return n;
}

struct filectx
{
	struct filedl d;
	CURL *h;
};

static size_t
file_write_easy(char *data, size_t size, size_t nmemb, void *ud)
{
	struct filectx *x = (struct filectx *)ud;
	struct filedl *d = &x->d;
	if (d->f == NULL) {
		// The first body byte: the status is final. 200 to a range request
		// means the server ignored it: start over. 206 for another offset
		// than the one asked for would append at the wrong place: restart.
		long code = 0;
		(void)curl_easy_getinfo(x->h, CURLINFO_RESPONSE_CODE, &code);
		if (code == 200) {
			d->have = 0;
			d->written = 0;
			d->f = dxr_posix_open_write(d->path, false); // never through a symbolic link
		} else if (code == 206) {
			if (d->range_start >= 0 && (uint64_t)d->range_start != d->have) {
				d->restart = true;
				return 0;
			}
			d->f = dxr_posix_open_write(d->path, true);
		} else {
			return size * nmemb; // an error page: read and dropped, the status decides
		}
		if (d->f == NULL) {
			dxr_log("  cannot write %s (%s)\n", d->path, strerror(errno));
			d->fail = true;
			return 0;
		}
	}
	return file_write(data, size, nmemb, d);
}

static uint64_t
size_of(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (f == NULL) {
		return 0;
	}
	(void)fseek(f, 0, SEEK_END);
	const long n = ftell(f);
	fclose(f);
	return n > 0 ? (uint64_t)n : 0;
}

//! Test-root-key builds: copy a fixture's local file.
static bool
copy_file_url(const char *url, const char *path, uint64_t expect_size)
{
	FILE *in = open_file_url(url);
	if (in == NULL) {
		dxr_log("  cannot read %s\n", url);
		return false;
	}
	FILE *out = dxr_posix_open_write(path, false);
	if (out == NULL) {
		fclose(in);
		return false;
	}
	static char buf[1 << 20];
	uint64_t total = 0;
	size_t got;
	bool ok = true;
	while ((got = fread(buf, 1, sizeof(buf), in)) > 0) {
		total += got;
		if (total > expect_size || fwrite(buf, 1, got, out) != got) {
			ok = false;
			break;
		}
	}
	fclose(in);
	ok = fclose(out) == 0 && ok && total == expect_size;
	if (!ok) {
		(void)remove(path);
	}
	return ok;
}

bool
dxr_http_get_file(const char *url, const char *path, uint64_t expect_size, bool octet)
{
	if (!url_allowed(url)) {
		return false;
	}
	if (is_file_url(url)) {
		return copy_file_url(url, path, expect_size);
	}
	for (int attempt = 0; attempt < ATTEMPTS; attempt++) {
		if (attempt > 0) {
			nap_ms(k_backoff_ms[attempt - 1]);
		}
		uint64_t have = size_of(path);
		if (have > expect_size) {
			(void)remove(path);
			have = 0;
		}
		if (have == expect_size && expect_size > 0) {
			return true;
		}
		CURL *h = curl_easy_init();
		if (h == NULL) {
			return false;
		}
		struct filectx x;
		memset(&x, 0, sizeof(x));
		x.h = h;
		x.d.path = path;
		x.d.have = have;
		x.d.written = have;
		x.d.expect = expect_size;
		x.d.range_start = -1;
		struct curl_slist *hdr = NULL;
		if (octet) {
			hdr = curl_slist_append(hdr, "Accept: application/octet-stream");
		}
		common_opts(h, url);
		if (hdr != NULL) {
			(void)curl_easy_setopt(h, CURLOPT_HTTPHEADER, hdr);
		}
		if (have > 0) {
			(void)curl_easy_setopt(h, CURLOPT_RESUME_FROM_LARGE, (curl_off_t)have);
		}
		(void)curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, file_header);
		(void)curl_easy_setopt(h, CURLOPT_HEADERDATA, &x.d);
		(void)curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, file_write_easy);
		(void)curl_easy_setopt(h, CURLOPT_WRITEDATA, &x);
		const CURLcode rc = curl_easy_perform(h);
		long code = 0;
		(void)curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &code);
		curl_easy_cleanup(h);
		curl_slist_free_all(hdr);
		if (x.d.f != NULL) {
			if (fclose(x.d.f) != 0) {
				x.d.fail = true;
			}
		}
		const int status = rc == CURLE_OK || x.d.f != NULL ? (int)code : -1;
		if (x.d.restart) {
			(void)remove(path);
			dxr_log("  server answered with a different range, restarting the download\n");
			continue;
		}
		if (status == 416) {
			(void)remove(path);
			continue;
		}
		if (x.d.f == NULL && status != 200 && status != 206) {
			if (!retryable(status)) {
				dxr_log("  download refused (HTTP %d): %s\n", status, url);
				return false;
			}
			dxr_log("  download %s (HTTP %d), retrying\n", status < 0 ? "interrupted" : "failed", status);
			continue;
		}
		if (rc == CURLE_OK && !x.d.fail && x.d.written == expect_size) {
			return true;
		}
		if (x.d.written > expect_size || (x.d.fail && x.d.written >= expect_size)) {
			(void)remove(path);
		}
		dxr_log("  download incomplete (%llu of %llu bytes), retrying\n", (unsigned long long)x.d.written,
		        (unsigned long long)expect_size);
	}
	return false;
}
