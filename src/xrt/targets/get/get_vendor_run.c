// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get: the order of work around a vendor's own installer, and
 *         what each ending means (get_vendor_setup.h).
 */

#include "get_vendor_setup.h"

#include <string.h>

//! How often, a second apart, the prerequisite is looked for once its installer ended.
#define VENDOR_LOOKS 10

//! There on two looks in a row: an installer that is undoing its work can leave a file for a moment.
static bool
settled_present(const struct dxr_vendor_ops *ops)
{
	int seen = 0;
	for (int i = 0; i < VENDOR_LOOKS; i++) {
		seen = ops->present(ops->user) ? seen + 1 : 0;
		if (seen >= 2) {
			return true;
		}
		ops->sleep_ms(1000);
	}
	return false;
}

//! Size, SHA-256 and signer of the held file. All three, every time.
static bool
held_file_ok(const struct dxr_vendor_setup *s, const struct dxr_vendor_ops *ops)
{
	uint64_t size = 0;
	char sha[65] = {0}, cn[256] = {0}, org[256] = {0};
	if (!ops->measure(ops->user, &size, sha)) {
		dxr_log("%s: the downloaded file could not be read -- refusing\n", s->rule->id);
		return false;
	}
	if (size != s->size) {
		dxr_log("%s: size mismatch (got %llu, catalog %llu) -- refusing\n", s->rule->id,
		        (unsigned long long)size, (unsigned long long)s->size);
		return false;
	}
	if (strcmp(sha, s->sha256) != 0) {
		dxr_log("%s: SHA-256 mismatch (got %s, catalog %s) -- refusing\n", s->rule->id, sha, s->sha256);
		return false;
	}
	if (!ops->signer(ops->user, cn, sizeof(cn), org, sizeof(org))) {
		dxr_log("%s: no valid Authenticode signature -- refusing\n", s->rule->id);
		return false;
	}
	if (!dxr_vendor_signer_ok(s->rule, cn, org)) {
		dxr_log("%s: signed by CN=\"%s\" O=\"%s\", not by CN=\"%s\" O=\"%s\" -- refusing\n", s->rule->id, cn,
		        org, s->rule->signer_cn, s->rule->signer_org);
		return false;
	}
	dxr_log("%s: verified (size and sha256 ok, signed by %s)\n", s->rule->id, cn);
	return true;
}

int
dxr_vendor_setup_run(const struct dxr_vendor_setup *s, const struct dxr_vendor_ops *ops)
{
	const char *id = s->rule->id;
	if (ops->is_elevated(ops->user)) {
		dxr_log("%s: not started from an elevated process: the vendor's installer asks for permission itself\n",
		        id);
		return DXR_GET_MUST_NOT_ELEVATE;
	}
	if (ops->present(ops->user)) {
		dxr_log("%s: already on this machine; nothing to do\n", id);
		return DXR_GET_OK;
	}
	if (!ops->begin(ops->user, s)) {
		dxr_log("%s: already being downloaded or installed\n", id);
		return DXR_GET_STILL_RUNNING;
	}
	dxr_log("%s: downloading %s from %s (%.1f MB)\n", id, s->file, s->rule->vendor, (double)s->size / 1048576.0);
	if (ops->download(ops->user, s) != DXR_GET_OK) {
		ops->end(ops->user, true);
		return DXR_GET_DOWNLOAD;
	}
	if (!ops->hold(ops->user, s)) {
		dxr_log("%s: the downloaded file could not be opened for checking\n", id);
		ops->end(ops->user, true); // whole, as far as is known; the next try checks it
		return DXR_GET_DOWNLOAD;
	}
	if (!held_file_ok(s, ops)) {
		ops->end(ops->user, false);
		return DXR_GET_VERIFY;
	}
	unsigned long code = 0;
	const enum dxr_vendor_run run = ops->run(ops->user, &code);
	if (run == DXR_VENDOR_RUN_STILL_RUNNING) {
		dxr_log("%s: the vendor's installer is still open; not waiting any longer\n", id);
		ops->end(ops->user, true);
		return DXR_GET_STILL_RUNNING;
	}
	if (run == DXR_VENDOR_RUN_FAILED) {
		ops->end(ops->user, true);
		return DXR_GET_CHILD;
	}
	if (run == DXR_VENDOR_RUN_DECLINED) {
		dxr_log("%s: the permission prompt was declined\n", id);
		ops->end(ops->user, true);
		return DXR_GET_STILL_MISSING;
	}
	dxr_log("%s: the vendor's installer ended (code %lu); looking for the software\n", id, code);
	const bool there = settled_present(ops);
	ops->end(ops->user, !there);
	if (!there) {
		dxr_log("%s: not on this machine: its installer was cancelled or did not finish\n", id);
		return DXR_GET_STILL_MISSING;
	}
	if (code != 0) {
		dxr_log("%s: found on this machine, but its installer reported a problem (code %lu)\n", id, code);
		return DXR_GET_VENDOR_UNSURE;
	}
	dxr_log("%s: installed\n", id);
	return DXR_GET_OK;
}
