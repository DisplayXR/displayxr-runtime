// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The Windows half of get_vendor_setup.h, with what its test replaces
 *         (tests/tests_get_vendor_setup.cpp runs the real file, signature and
 *         process code against files already on the machine).
 *
 * dxr-get itself sets `present` and nothing else. None of these can be set
 * from a command line, the environment or the catalog.
 */

#pragma once

#include "get_vendor_setup.h"

#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

struct dxr_vendor_hooks
{
	void *user;
	bool (*present)(void *user); //!< required: the prerequisite's detect rules
	//! NULL: @ref dxr_http_get_file_direct.
	bool (*fetch)(void *user, const char *url, const wchar_t *path, uint64_t size);
	const wchar_t *base_dir; //!< NULL: %LOCALAPPDATA%\DisplayXR\VendorSetup
	unsigned wait_ms;        //!< 0: the longest wait for an installer with a person in front of it
};

//! The real machine's @ref dxr_vendor_ops. One run at a time in a process.
void
dxr_vendor_ops_win(const struct dxr_vendor_hooks *hooks, struct dxr_vendor_ops *out);

//! dxr_os_vendor_sweep() in @p base_dir (NULL: the real folder), for any process.
void
dxr_vendor_sweep_win(const wchar_t *base_dir);

#ifdef __cplusplus
}
#endif
