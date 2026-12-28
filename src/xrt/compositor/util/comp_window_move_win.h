// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Is a window being dragged or edge-resized?
 * @ingroup comp_util
 */

#pragma once

#include <windows.h>
#include <stdbool.h>

//! The window (or its top-level) is in a move/size modal loop: a drag or an
//! edge resize in progress. Works for an app's own window.
static inline bool
comp_window_in_move_size(HWND hwnd)
{
	const DWORD tid = hwnd != NULL ? GetWindowThreadProcessId(hwnd, NULL) : 0;
	if (tid == 0) {
		return false;
	}
	GUITHREADINFO gti;
	ZeroMemory(&gti, sizeof(gti));
	gti.cbSize = sizeof(gti);
	if (!GetGUIThreadInfo(tid, &gti) || (gti.flags & GUI_INMOVESIZE) == 0) {
		return false;
	}
	return gti.hwndMoveSize == hwnd || gti.hwndMoveSize == GetAncestor(hwnd, GA_ROOT);
}
