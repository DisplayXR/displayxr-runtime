// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get: which vendor installers may be started (get_vendor_setup.h).
 */

#include "get_vendor_setup.h"

#include <stdio.h>
#include <string.h>

/*
 * THE LIST. Adding a row lets dxr-get start another company's installer on
 * users' machines: it takes a code review and a release, never a catalog edit.
 *
 * The URL's host is S3's shared regional endpoint, where the first path
 * segment is the owner's bucket. So `url_dir` carries the bucket: the host
 * alone would allow anybody's bucket.
 */
static const struct dxr_vendor_rule k_rules[] = {
    {
        .id = "ultraleap-tracking",
        .item_id = "ultraleap",
        .prereq_name = "Ultraleap tracking software",
        .vendor = "Ultraleap",
        .signer_cn = "Ultraleap Limited",
        .signer_org = "Ultraleap Limited",
        .url_dir = "https://s3.eu-west-1.amazonaws.com/downloads.ultraleap.com/software/tracking-software/",
        .file_prefix = "tracking-software-windows-",
        .file_suffix = ".exe",
        .service = "UltraleapTracking",
    },
};

//! No vendor installer is larger than this; a catalog that says so is wrong.
#define VENDOR_MAX_BYTES (4.0 * 1024 * 1024 * 1024)

static const char *
str_of(const cJSON *o, const char *k)
{
	const cJSON *v = cJSON_IsObject(o) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
	return cJSON_IsString(v) ? v->valuestring : NULL;
}

const struct dxr_vendor_rule *
dxr_vendor_rule_find(const char *id)
{
	for (size_t i = 0; id != NULL && i < sizeof(k_rules) / sizeof(k_rules[0]); i++) {
		if (strcmp(k_rules[i].id, id) == 0) {
			return &k_rules[i];
		}
	}
	return NULL;
}

const struct dxr_vendor_rule *
dxr_vendor_rule_at(int i)
{
	return i >= 0 && (size_t)i < sizeof(k_rules) / sizeof(k_rules[0]) ? &k_rules[i] : NULL;
}

const struct dxr_vendor_rule *
dxr_vendor_rule_for(const char *item_id, const char *prereq_name)
{
	for (size_t i = 0; item_id != NULL && prereq_name != NULL && i < sizeof(k_rules) / sizeof(k_rules[0]); i++) {
		if (strcmp(k_rules[i].item_id, item_id) == 0 && strcmp(k_rules[i].prereq_name, prereq_name) == 0) {
			return &k_rules[i];
		}
	}
	return NULL;
}

//! Digits in two to four groups, with single dots between: nothing that could move a path.
static bool
version_ok(const char *v)
{
	if (v == NULL || strlen(v) >= sizeof(((struct dxr_vendor_setup *)0)->version)) {
		return false;
	}
	int groups = 0;
	for (;;) {
		const size_t n = strspn(v, "0123456789");
		if (n == 0) {
			return false;
		}
		groups++;
		v += n;
		if (*v == '\0') {
			return groups >= 2 && groups <= 4;
		}
		if (*v++ != '.') {
			return false;
		}
	}
}

bool
dxr_vendor_setup_read(const char *item_id,
                      const cJSON *req,
                      const char *platform,
                      struct dxr_vendor_setup *out,
                      char *why,
                      size_t why_size)
{
	memset(out, 0, sizeof(*out));
	why[0] = '\0';
	const cJSON *vs = cJSON_IsObject(req) ? cJSON_GetObjectItemCaseSensitive(req, "vendor_setup") : NULL;
	if (vs == NULL) {
		return false;
	}
	struct dxr_vendor_setup s;
	memset(&s, 0, sizeof(s));
	const char *kind = str_of(req, "kind"), *name = str_of(req, "name");
	s.rule = dxr_vendor_rule_find(str_of(vs, "id"));
	if (s.rule == NULL) {
		(void)snprintf(why, why_size, "this dxr-get knows no vendor installer of that id");
		return false;
	}
	if (item_id == NULL || strcmp(item_id, s.rule->item_id) != 0 || kind == NULL || strcmp(kind, "external") != 0 ||
	    name == NULL || strcmp(name, s.rule->prereq_name) != 0) {
		(void)snprintf(why, why_size, "vendor installer %s does not belong to that prerequisite", s.rule->id);
		return false;
	}
	if (cJSON_GetObjectItemCaseSensitive(req, "asset") != NULL) {
		(void)snprintf(why, why_size, "a prerequisite is installed by dxr-get or by its vendor, not both");
		return false;
	}
	if (platform == NULL || strcmp(platform, "windows-x64") != 0) {
		(void)snprintf(why, why_size, "vendor installers are run on Windows only");
		return false;
	}
	const cJSON *a = cJSON_GetObjectItemCaseSensitive(vs, platform);
	const char *version = str_of(a, "version"), *url = str_of(a, "url"), *sha = str_of(a, "sha256");
	const cJSON *size = cJSON_IsObject(a) ? cJSON_GetObjectItemCaseSensitive(a, "size") : NULL;
	if (!version_ok(version)) {
		(void)snprintf(why, why_size, "%s: the catalog gives no usable version", s.rule->id);
		return false;
	}
	(void)snprintf(s.version, sizeof(s.version), "%s", version);
	(void)snprintf(s.file, sizeof(s.file), "%s%s%s", s.rule->file_prefix, version, s.rule->file_suffix);
	(void)snprintf(s.url, sizeof(s.url), "%s%s/%s", s.rule->url_dir, version, s.file);
	// The whole URL, not its host or a prefix: no other scheme, port, user,
	// query, `..` or escape has to be thought about.
	if (url == NULL || strcmp(url, s.url) != 0) {
		(void)snprintf(why, why_size, "%s: the catalog names an address this dxr-get does not download it from",
		               s.rule->id);
		return false;
	}
	if (sha == NULL || strlen(sha) != 64 || strspn(sha, "0123456789abcdef") != 64) {
		(void)snprintf(why, why_size, "%s: the catalog gives no SHA-256", s.rule->id);
		return false;
	}
	(void)snprintf(s.sha256, sizeof(s.sha256), "%s", sha);
	if (!cJSON_IsNumber(size) || !(size->valuedouble >= 1) || size->valuedouble > VENDOR_MAX_BYTES ||
	    size->valuedouble != (double)(uint64_t)size->valuedouble) {
		(void)snprintf(why, why_size, "%s: the catalog gives no usable size", s.rule->id);
		return false;
	}
	s.size = (uint64_t)size->valuedouble;
	const char *after = str_of(vs, "after");
	if (after != NULL && strlen(after) < sizeof(s.after)) {
		(void)snprintf(s.after, sizeof(s.after), "%s", after);
	}
	*out = s;
	return true;
}

bool
dxr_vendor_signer_ok(const struct dxr_vendor_rule *rule, const char *cn, const char *org)
{
	return rule != NULL && cn != NULL && org != NULL && cn[0] != '\0' && org[0] != '\0' &&
	       strcmp(cn, rule->signer_cn) == 0 && strcmp(org, rule->signer_org) == 0;
}
