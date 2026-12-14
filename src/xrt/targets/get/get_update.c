// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get: which of two public builds is the newer. See get_update.h.
 */

#include "get_update.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

//! Reads 1 to 9 digits (so no overflow), no leading zero but "0" itself.
static bool
take_number(const char **p, unsigned long *out)
{
	const char *s = *p;
	int n = 0;
	unsigned long v = 0;
	while (s[n] >= '0' && s[n] <= '9') {
		if (n == 9) {
			return false;
		}
		v = v * 10 + (unsigned long)(s[n] - '0');
		n++;
	}
	if (n == 0 || (n > 1 && s[0] == '0')) {
		return false;
	}
	*p = s + n;
	*out = v;
	return true;
}

static bool
take(const char **p, const char *word)
{
	const size_t n = strlen(word);
	if (strncmp(*p, word, n) != 0) {
		return false;
	}
	*p += n;
	return true;
}

static bool
take_version(const char **p, unsigned long v[3])
{
	return take_number(p, &v[0]) && take(p, ".") && take_number(p, &v[1]) && take(p, ".") && take_number(p, &v[2]);
}

bool
dxr_build_parse(const char *s, struct dxr_build *out)
{
	memset(out, 0, sizeof(*out));
	if (s == NULL) {
		return false;
	}
	unsigned long tag[3], counter = 0;
	if (!take_version(&s, out->base) || !take(&s, "-v") || !take_version(&s, tag) ||
	    memcmp(tag, out->base, sizeof(tag)) != 0) {
		return false;
	}
	out->kind = DXR_BUILD_FINAL;
	if (take(&s, "-rc")) {
		out->kind = DXR_BUILD_RC;
	} else if (take(&s, "-leia")) {
		out->kind = DXR_BUILD_LEIA;
	}
	if (out->kind != DXR_BUILD_FINAL && !take_number(&s, &out->n)) {
		return false;
	}
	// The channel (QA, DEV): says who built it, not which is newer.
	if (*s == '-') {
		s++;
		const char *start = s;
		while (*s >= 'A' && *s <= 'Z') {
			s++;
		}
		if (s == start) {
			return false;
		}
	}
	if (!take(&s, "+") || !take_number(&s, &counter) || !take(&s, ".")) {
		return false;
	}
	const size_t hex = strspn(s, "0123456789abcdef");
	return hex >= 7 && hex <= 40 && s[hex] == '\0';
}

static int
base_cmp(const struct dxr_build *a, const struct dxr_build *b)
{
	for (int i = 0; i < 3; i++) {
		if (a->base[i] != b->base[i]) {
			return a->base[i] < b->base[i] ? -1 : 1;
		}
	}
	return 0;
}

bool
dxr_build_newer(const struct dxr_build *a, const struct dxr_build *b)
{
	const int c = base_cmp(a, b);
	if (c != 0) {
		return c > 0;
	}
	if (a->kind == b->kind) {
		return a->n > b->n;
	}
	return a->kind == DXR_BUILD_FINAL && b->kind == DXR_BUILD_RC;
}

bool
dxr_build_same(const struct dxr_build *a, const struct dxr_build *b)
{
	return base_cmp(a, b) == 0 && a->kind == b->kind && a->n == b->n;
}

void
dxr_build_label(const struct dxr_build *b, char *out, size_t cap)
{
	if (b->kind == DXR_BUILD_FINAL) {
		(void)snprintf(out, cap, "%lu.%lu.%lu", b->base[0], b->base[1], b->base[2]);
	} else {
		(void)snprintf(out, cap, "%lu.%lu.%lu-%s%lu", b->base[0], b->base[1], b->base[2],
		               b->kind == DXR_BUILD_RC ? "rc" : "leia", b->n);
	}
}
