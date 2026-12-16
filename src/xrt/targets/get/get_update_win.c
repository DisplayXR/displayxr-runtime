// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  dxr-get, Windows: are the files of a prerequisite held open? See get_os.h.
 */

#include "get_os.h"

#include <windows.h>

#include <stdio.h>
#include <wchar.h>

//! Depth-first, at most @p depth folders down; links are not followed. @p dir is changed and put back.
static bool
tree_in_use(wchar_t *dir, size_t cap, int depth, char *which, size_t which_cap)
{
	const size_t len = wcslen(dir);
	if (len + 3 > cap) {
		return false;
	}
	(void)_snwprintf(dir + len, cap - len, L"\\*");
	WIN32_FIND_DATAW fd;
	HANDLE f = FindFirstFileW(dir, &fd);
	dir[len] = L'\0';
	if (f == INVALID_HANDLE_VALUE) {
		return false;
	}
	bool held = false;
	do {
		if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0 ||
		    (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 || len + 2 + wcslen(fd.cFileName) > cap) {
			continue;
		}
		(void)_snwprintf(dir + len, cap - len, L"\\%ls", fd.cFileName);
		if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
			held = depth > 0 && tree_in_use(dir, cap, depth - 1, which, which_cap);
		} else {
			const wchar_t *dot = wcsrchr(fd.cFileName, L'.');
			if (dot != NULL && (_wcsicmp(dot, L".dll") == 0 || _wcsicmp(dot, L".exe") == 0)) {
				// Windows refuses write access to a file that is mapped as a program.
				HANDLE h = CreateFileW(dir, GENERIC_WRITE,
				                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
				                       OPEN_EXISTING, 0, NULL);
				if (h != INVALID_HANDLE_VALUE) {
					CloseHandle(h);
				} else {
					const DWORD e = GetLastError();
					held = e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION ||
					       e == ERROR_USER_MAPPED_FILE;
					if (held && WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, which,
					                                (int)which_cap, NULL, NULL) <= 0) {
						(void)snprintf(which, which_cap, "one of its files");
					}
				}
			}
		}
		dir[len] = L'\0';
	} while (!held && FindNextFileW(f, &fd));
	FindClose(f);
	dir[len] = L'\0';
	return held;
}

bool
dxr_os_files_in_use(const char *dir, char *which, size_t cap)
{
	// The registry reader returns ANSI (RegGetValueA).
	wchar_t w[1024];
	if (dir == NULL || MultiByteToWideChar(CP_ACP, 0, dir, -1, w, 1024) <= 0) {
		return false;
	}
	size_t l = wcslen(w);
	while (l > 3 && (w[l - 1] == L'\\' || w[l - 1] == L'/')) {
		w[--l] = L'\0';
	}
	if (l <= 3) {
		(void)snprintf(which, cap, "%s", dir);
		return true; // a drive, not a program's folder: refuse (the plan never gets here)
	}
	return tree_in_use(w, 1024, 4, which, cap);
}
