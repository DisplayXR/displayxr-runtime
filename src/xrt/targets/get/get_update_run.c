// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get: the order of work around a prerequisite's update. See get_update.h.
 */

#include "get_update.h"

int
dxr_update_run(const struct dxr_update_ops *ops, const char *name, const char *dir, const char *build)
{
	struct dxr_build want, got;
	char which[300] = {0}, now[128] = {0};
	if (!dxr_build_parse(build, &want)) {
		dxr_log("%s: \"%s\" is not a build that can be checked afterwards; not updated\n", name, build);
		return DXR_GET_NOT_UPDATED;
	}
	for (int i = 0; ops->in_use(ops->ud, dir, which, sizeof(which)); i++) {
		if (i + 1 >= DXR_UPDATE_IN_USE_TRIES) {
			dxr_log(
			    "%s: %s is in use by another program, so it cannot be replaced. Nothing was changed: close "
			    "the programs that use it and try again.\n",
			    name, which);
			return DXR_GET_IN_USE;
		}
		// The hosts may have been started again since the service was stopped.
		ops->quiesce(ops->ud);
		ops->sleep_ms(ops->ud, DXR_UPDATE_IN_USE_WAIT_MS);
	}
	if (!ops->mark(ops->ud, name, build)) {
		dxr_log("%s: the start of its update could not be recorded; nothing was changed\n", name);
		return DXR_GET_NOT_UPDATED;
	}
	const int r = ops->run(ops->ud);
	// An app can start the service while the installer runs (it takes minutes). Such a service has the old
	// files, or half of the new ones: it must not be the one that stays, however the installer ended.
	ops->quiesce(ops->ud);
	if (r != DXR_GET_OK) {
		dxr_log("%s: its update did not finish; `list` offers it again\n", name);
		return r;
	}
	if (!ops->installed(ops->ud, now, sizeof(now)) || !dxr_build_parse(now, &got) || !dxr_build_same(&got, &want)) {
		dxr_log("%s: its installer ended without an error, but this machine records %s, not %s: not updated\n",
		        name, now[0] != '\0' ? now : "no version", build);
		return DXR_GET_NOT_UPDATED;
	}
	if (!ops->mark(ops->ud, name, NULL)) {
		dxr_log("%s: updated, but the record of its start could not be removed; `list` offers it again\n",
		        name);
		return DXR_GET_NOT_UPDATED;
	}
	dxr_log("%s: updated to %s\n", name, now);
	return DXR_GET_OK;
}
