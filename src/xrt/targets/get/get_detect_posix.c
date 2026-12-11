// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get detection inputs, POSIX half. A file at an absolute path is
 *         all the Linux engine reads today: no catalog item that lists a Linux
 *         asset carries an `edid` or `usb` rule yet, so the monitor and USB
 *         evidence is empty (and those rules never match here). Reading them
 *         from sysfs is a follow-up (dxr-get.md, "Not implemented yet").
 */

#include "get.h"

#include <sys/stat.h>

int
dxr_detect_edids(struct dxr_edid_id *out, int max)
{
	(void)out;
	(void)max;
	return 0;
}

int
dxr_detect_usb(struct dxr_usb_id *out, int max)
{
	(void)out;
	(void)max;
	return 0;
}

bool
dxr_file_exists(const char *path)
{
	struct stat st;
	return path != NULL && stat(path, &st) == 0;
}
