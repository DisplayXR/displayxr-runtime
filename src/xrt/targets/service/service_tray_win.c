// Copyright 2026, DisplayXR
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Windows system tray icon for DisplayXR service.
 * @ingroup ipc
 */

#include "service_tray_win.h"
#include "service_orchestrator.h"
#include "service_workspace_registry.h"

#include <windows.h>
#include <dbt.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/u_crash_guard.h"
#include "util/u_logging.h"

#include "server/ipc_server_interface.h" // ADR-045: ipc_server_request_display_reprobe
#include "server/ipc_server_stereo_camera.h" // ADR-043 R3: camera indicator, prompt, kill switch, lock
#include "target_plugin_loader.h"        // ADR-045: per-plug-in platform state for the tooltip
#include "util/u_status_snapshot.h"      // ADR-045 Amendment 2026-11-22: the platform-remedy line

#include <wtsapi32.h> // WTSRegisterSessionNotification (lock-screen suspension)

#define IDI_DISPLAYXR_ICON_WHITE 101
#define IDI_DISPLAYXR_ICON_BLACK 102
#define WM_TRAYICON              (WM_APP + 1)

// Menu command IDs
#define IDM_WORKSPACE_ENABLE    1010
#define IDM_WORKSPACE_DISABLE   1011
#define IDM_WORKSPACE_AUTO      1012
#define IDM_START_ON_LOGIN  1030
#define IDM_DASHBOARD       1002
#define IDM_EXIT            1001
// ADR-043 R3: stereo camera indicator / kill switch / sharing toggle
#define IDM_CAMERA_STOP     1060
#define IDM_CAMERA_SHARING  1061
// ADR-045 Amendment 2026-11-22: open the active plug-in's platform-update page
#define IDM_PLATFORM_REMEDY 1070
#define WM_CAMERA_PROMPT (WM_APP + 2)       //!< lParam = struct cam_prompt_req * (heap; the tray owns it)
#define WM_CAMERA_PROMPT_CLOSE (WM_APP + 3) //!< wParam = request generation (close its dialog)
#define WM_CAMERA_INDICATOR     (WM_APP + 4) //!< refresh icon + tooltip now
#define WM_CAMERA_NOTICE (WM_APP + 5)        //!< lParam = struct cam_notice * (heap; the tray frees it)

// ADR-045: tooltip refresh of the display-processor status line.
#define TRAY_STATUS_TIMER_ID 1
#define TRAY_STATUS_PERIOD_MS 5000

// Workspace published-action IDs. Range matches
// WORKSPACE_REGISTRY_MAX_ACTIONS (16) with a small margin for growth.
#define IDM_WORKSPACE_ACTION_BASE 1040
#define IDM_WORKSPACE_ACTION_END  1059


/*
 *
 * Static state
 *
 */

static HWND s_tray_hwnd = NULL;
static HANDLE s_tray_thread = NULL;
static HANDLE s_ready_event = NULL;
static NOTIFYICONDATAW s_nid;
static service_tray_shutdown_cb s_shutdown_cb = NULL;
static service_tray_config_change_cb s_config_cb = NULL;
static struct service_config s_config;

// ADR-043 R3: camera in-use icon (base icon + red dot) and the pending prompt.
static HICON s_icon_base = NULL;
static HICON s_icon_inuse = NULL;
static bool s_camera_in_use = false;

/*!
 * One consent prompt's dialog text. Heap-allocated by the requester and handed
 * to the tray thread with WM_CAMERA_PROMPT, which owns it from then on (the
 * dialog frees it on WM_NCDESTROY) — the requester never touches it again, so
 * a dialog can outlive the request without pointing at a dead stack frame.
 */
struct cam_prompt_req
{
	wchar_t title[256];
	wchar_t body[512];
	uint64_t gen; //!< the hand-off generation this dialog answers
	bool no_once; //!< ADR-061 share prompt: Deny / Allow only, no "Allow once"
	HFONT font;   //!< the dialog's font (deleted with it), may be NULL
};

/*
 * #1842: the request / answer hand-off. s_cam_lock guards s_cam_handoff and
 * s_cam_done; the IPC thread waiting in tray_camera_prompt and the tray thread
 * whose buttons answer both take it. Whoever moves the request out of PENDING
 * first wins; an answer after the requester gave up is dropped, never stored.
 */
static SRWLOCK s_cam_lock = SRWLOCK_INIT;
static struct u_camera_consent_handoff s_cam_handoff; //!< under s_cam_lock
static HANDLE s_cam_done = NULL;                      //!< under s_cam_lock: wakes the current requester
static HWND s_cam_dlg = NULL;                         //!< tray thread only: the dialog on screen


/*
 *
 * Theme detection
 *
 */

// Detect whether the Windows taskbar is using a dark theme.
// Returns true if dark (white icon needed), false if light (black icon needed).
static bool
is_taskbar_dark_theme(void)
{
	HKEY hKey;
	DWORD value = 1; // default to light theme (0 = dark, 1 = light for AppsUseLightTheme)
	DWORD size = sizeof(value);

	if (RegOpenKeyExW(HKEY_CURRENT_USER,
	                  L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
	                  0, KEY_READ, &hKey) == ERROR_SUCCESS) {
		RegQueryValueExW(hKey, L"SystemUsesLightTheme", NULL, NULL, (LPBYTE)&value, &size);
		RegCloseKey(hKey);
	}

	return value == 0; // 0 = dark theme → need white icon
}

static HICON
load_theme_icon(void)
{
	HINSTANCE hInst = GetModuleHandleW(NULL);
	int resId = is_taskbar_dark_theme() ? IDI_DISPLAYXR_ICON_WHITE : IDI_DISPLAYXR_ICON_BLACK;
	HICON icon = LoadIconW(hInst, MAKEINTRESOURCEW(resId));
	if (!icon) {
		icon = LoadIconW(NULL, MAKEINTRESOURCEW(32512) /* IDI_APPLICATION */);
	}
	return icon;
}


/*
 *
 * Menu helpers
 *
 */

//! Map service_child_mode to the corresponding menu ID for the workspace submenu.
static UINT
workspace_mode_to_id(enum service_child_mode m)
{
	switch (m) {
	case SERVICE_CHILD_ENABLE: return IDM_WORKSPACE_ENABLE;
	case SERVICE_CHILD_DISABLE: return IDM_WORKSPACE_DISABLE;
	default: return IDM_WORKSPACE_AUTO;
	}
}

//! Map a published "lifecycle:*" action type to its service_child_mode.
//! Returns true on match.
static bool
lifecycle_type_to_mode(const char *type, enum service_child_mode *out)
{
	if (strcmp(type, "lifecycle:enable") == 0) {
		*out = SERVICE_CHILD_ENABLE;
		return true;
	}
	if (strcmp(type, "lifecycle:auto") == 0) {
		*out = SERVICE_CHILD_AUTO;
		return true;
	}
	if (strcmp(type, "lifecycle:disable") == 0) {
		*out = SERVICE_CHILD_DISABLE;
		return true;
	}
	return false;
}

//! Id of the active workspace controller ("" when none).
static const char *
active_controller_id(void)
{
	const struct workspace_controller_entry *entry = service_orchestrator_get_workspace_entry();
	return entry != NULL ? entry->id : "";
}

//! The active controller's effective mode as the menu should show it
//! (display dashboard phase 8: a per-controller entry in service.json wins
//! over the top-level `workspace` spelling).
static enum service_child_mode
effective_workspace_mode(void)
{
	struct service_launch_resolved r;
	service_config_resolve_launch(&s_config, active_controller_id(), true, &r);
	return r.mode;
}

//! Append a workspace-controller-published Actions list to @p sub. Returns
//! true if at least one menu item was appended (caller can decide whether
//! to fall back to hardcoded defaults). Marks the active lifecycle mode
//! with MF_CHECKED.
static bool
append_published_actions(HMENU sub, const struct workspace_controller_entry *entry)
{
	if (entry == NULL || entry->n_actions <= 0) {
		return false;
	}

	int appended = 0;
	for (int i = 0; i < entry->n_actions; i++) {
		const struct workspace_controller_action *a = &entry->actions[i];

		if (strcmp(a->type, "separator") == 0) {
			AppendMenuW(sub, MF_SEPARATOR, 0, NULL);
			appended++;
			continue;
		}

		// Convert UTF-8 label to wide for the menu API.
		wchar_t label_wide[256];
		if (MultiByteToWideChar(CP_UTF8, 0, a->label, -1,
		                        label_wide, ARRAYSIZE(label_wide)) == 0) {
			// Skip unrenderable labels rather than crashing.
			continue;
		}

		UINT id = IDM_WORKSPACE_ACTION_BASE + i;
		UINT flags = MF_STRING;

		// Mark the active lifecycle mode with a checkmark.
		enum service_child_mode mode;
		if (lifecycle_type_to_mode(a->type, &mode) && mode == effective_workspace_mode()) {
			flags |= MF_CHECKED;
		}

		AppendMenuW(sub, flags, id, label_wide);
		appended++;
	}

	return appended > 0;
}

//! Resolve a binary that ships next to displayxr-service.exe (same Runtime
//! dir) into @p out. Returns true and a NUL-terminated path on success.
static bool
resolve_sibling_exe(const wchar_t *name, wchar_t *out, size_t cap)
{
	wchar_t dir[MAX_PATH];
	DWORD len = GetModuleFileNameW(NULL, dir, ARRAYSIZE(dir));
	if (len == 0 || len >= ARRAYSIZE(dir)) {
		return false;
	}
	wchar_t *slash = wcsrchr(dir, L'\\');
	if (slash == NULL) {
		return false;
	}
	*(slash + 1) = L'\0';
	// dir now ends in a backslash; append the binary name.
	if (wcscpy_s(out, cap, dir) != 0 || wcscat_s(out, cap, name) != 0) {
		return false;
	}
	return true;
}

//! Resolve the DXR Dashboard (Avalonia, src/dashboard/) beside the
//! service. False when it is not installed — a package built without dotnet
//! has no dashboard.
static bool
resolve_dashboard_exe(wchar_t *path, size_t cap)
{
	return resolve_sibling_exe(L"displayxr-dashboard.exe", path, cap) &&
	       GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES;
}

//! Launch the Dashboard (best-effort; runs in the user's session since the
//! service tray itself does).
static void
launch_dashboard(void)
{
	wchar_t path[MAX_PATH];
	if (!resolve_dashboard_exe(path, ARRAYSIZE(path))) {
		return;
	}
	// ShellExecute "open" is enough — we don't need its handle. A second
	// launch raises the first (the dashboard is single-instance per logon
	// session).
	ShellExecuteW(NULL, L"open", path, NULL, NULL, SW_SHOWNORMAL);
}

/*!
 * The https URL the platform-remedy menu item opens, captured when the menu
 * was built so a click opens exactly the page the menu showed. Tray thread
 * only (menu build and WM_COMMAND both run there).
 */
static wchar_t s_remedy_url[XRT_PLUGIN_PLATFORM_ACTION_URL_MAX];

/*!
 * ADR-045 Amendment 2026-11-22: when the ACTIVE plug-in reports a platform
 * remedy, add its notice (greyed, the plug-in's words verbatim) and — when it
 * gave an https URL — a clickable item labelled with its action label.
 * Advisory: nothing else changes. Returns true when it added anything.
 */
static bool
append_platform_remedy(HMENU menu)
{
	s_remedy_url[0] = L'\0';
	struct target_plugin_status st[16];
	const int n = target_plugin_get_status(st, 16);
	for (int i = 0; i < n; i++) {
		const struct target_plugin_status *p = &st[i];
		char line[512];
		if (p->result != TARGET_PLUGIN_RESULT_ACTIVE ||
		    !u_status_remedy_format(&p->remedy, line, sizeof(line))) {
			continue;
		}
		// The menu line without the URL (it is the click target below).
		struct xrt_status_platform_remedy shown = p->remedy;
		shown.action_url[0] = '\0';
		shown.action_label[0] = '\0';
		(void)u_status_remedy_format(&shown, line, sizeof(line));
		const char *name = p->display_name[0] != '\0' ? p->display_name : p->id;
		char text[640];
		snprintf(text, sizeof(text), "%s: %s", name, line);
		wchar_t wtext[640];
		if (MultiByteToWideChar(CP_UTF8, 0, text, -1, wtext, ARRAYSIZE(wtext)) == 0) {
			wcscpy_s(wtext, ARRAYSIZE(wtext),
			         p->remedy.update_required ? L"Platform update required"
			                                   : L"Platform update recommended");
		}
		AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, wtext);
		if (p->remedy.action_url[0] != '\0' && target_plugin_remedy_url_ok(p->remedy.action_url) &&
		    MultiByteToWideChar(CP_UTF8, 0, p->remedy.action_url, -1, s_remedy_url, ARRAYSIZE(s_remedy_url)) !=
		        0) {
			wchar_t wlabel[XRT_PLUGIN_PLATFORM_ACTION_LABEL_MAX + 4];
			if (p->remedy.action_label[0] == '\0' ||
			    MultiByteToWideChar(CP_UTF8, 0, p->remedy.action_label, -1, wlabel, ARRAYSIZE(wlabel)) ==
			        0) {
				wcscpy_s(wlabel, ARRAYSIZE(wlabel), L"Get the update");
			}
			wcscat_s(wlabel, ARRAYSIZE(wlabel), L"...");
			AppendMenuW(menu, MF_STRING, IDM_PLATFORM_REMEDY, wlabel);
		} else {
			s_remedy_url[0] = L'\0';
		}
		AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
		return true;
	}
	return false;
}

//! Open the page @ref append_platform_remedy captured (https only, checked when captured).
static void
open_platform_remedy(void)
{
	if (s_remedy_url[0] == L'\0') {
		return;
	}
	ShellExecuteW(NULL, L"open", s_remedy_url, NULL, NULL, SW_SHOWNORMAL);
}

//! Build and show the tray context menu at the cursor position.
static void
show_context_menu(HWND hwnd)
{
	POINT pt;
	GetCursorPos(&pt);

	// Re-enumerate the workspace controller registry so a shell installed
	// (or uninstalled) after the service started shows up immediately on
	// the next right-click — no service restart required. One registry
	// walk per menu open is cheap.
	service_orchestrator_refresh_workspace_controller();

	// Main menu
	HMENU menu = CreatePopupMenu();

	// DXR Dashboard — top-level entry, shown only when it is installed
	// alongside the service. It's a runtime-level diagnostic, not a
	// workspace-app action, so it lives on the always-on service tray rather
	// than a workspace controller's submenu.
	wchar_t dashboard_path[MAX_PATH];
	if (resolve_dashboard_exe(dashboard_path, ARRAYSIZE(dashboard_path))) {
		AppendMenuW(menu, MF_STRING, IDM_DASHBOARD, L"DXR Dashboard");
		AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
	}

	// ADR-045 Amendment 2026-11-22: the active plug-in's platform update notice.
	(void)append_platform_remedy(menu);

	// Workspace submenu — only built when a controller binary is detected.
	// Bare runtime (no controller installed) gets no workspace entry at all,
	// which is the honest reflection of what the runtime can do on its own.
	//
	// The submenu items themselves come from the controller's published
	// `Actions\*` registry subkeys when present (V2.J Part 2). If the
	// controller has not adopted that contract yet, fall back to the
	// hardcoded Enable / Auto / Disable defaults — preserves UX for any
	// controller not shipping `Actions`.
	if (service_orchestrator_is_workspace_available()) {
		const struct workspace_controller_entry *entry =
		    service_orchestrator_get_workspace_entry();

		HMENU workspace_sub = CreatePopupMenu();
		if (!append_published_actions(workspace_sub, entry)) {
			AppendMenuW(workspace_sub, MF_STRING, IDM_WORKSPACE_ENABLE, L"Enable");
			AppendMenuW(workspace_sub, MF_STRING, IDM_WORKSPACE_AUTO, L"Auto");
			AppendMenuW(workspace_sub, MF_STRING, IDM_WORKSPACE_DISABLE, L"Disable");
			CheckMenuRadioItem(workspace_sub, IDM_WORKSPACE_ENABLE, IDM_WORKSPACE_AUTO,
			                   workspace_mode_to_id(effective_workspace_mode()), MF_BYCOMMAND);
		}

		// Display dashboard phase 8: the configured launch combo
		// (service.json; `displayxr-cli workspace set <id> --hotkey`), never a
		// hard-coded combo. Informational, so greyed.
		{
			const char *combo = service_orchestrator_get_launch_hotkey();
			wchar_t combo_wide[64] = L"";
			if (combo != NULL && combo[0] != '\0') {
				MultiByteToWideChar(CP_UTF8, 0, combo, -1, combo_wide, ARRAYSIZE(combo_wide));
			}
			wchar_t line[96];
			_snwprintf_s(line, ARRAYSIZE(line), _TRUNCATE, L"Launch hotkey: %ls",
			             combo_wide[0] != L'\0' ? combo_wide : L"none");
			AppendMenuW(workspace_sub, MF_SEPARATOR, 0, NULL);
			AppendMenuW(workspace_sub, MF_STRING | MF_GRAYED, 0, line);
		}

		// Convert UTF-8 display name to wide for the parent menu item.
		const char *name_utf8 = service_orchestrator_get_workspace_display_name();
		wchar_t name_wide[256];
		if (name_utf8 == NULL || name_utf8[0] == '\0' ||
		    MultiByteToWideChar(CP_UTF8, 0, name_utf8, -1,
		                        name_wide, ARRAYSIZE(name_wide)) == 0) {
			wcscpy_s(name_wide, ARRAYSIZE(name_wide), L"Workspace Controller");
		}
		AppendMenuW(menu, MF_POPUP, (UINT_PTR)workspace_sub, name_wide);
	}

	// ADR-043 R3: camera indicator line, kill switch, sharing toggle.
	{
		struct ipc_server_stereo_camera_status cst;
		bool have = ipc_server_stereo_camera_get_status(&cst);
		wchar_t line[256];
		if (!have || cst.camera_count == 0) {
			wcscpy_s(line, ARRAYSIZE(line), (have && !cst.sharing_enabled) ? L"3D camera: sharing off" : L"3D camera: none");
		} else if (cst.share_streams > 0 && cst.started_streams == cst.share_streams) {
			wchar_t what[128];
			MultiByteToWideChar(CP_UTF8, 0, cst.shares, -1, what, ARRAYSIZE(what));
			_snwprintf_s(line, ARRAYSIZE(line), _TRUNCATE, L"Sharing %ls", what);
		} else if (cst.started_streams > 0) {
			wchar_t who[128];
			MultiByteToWideChar(CP_UTF8, 0, cst.consumers, -1, who, ARRAYSIZE(who));
			_snwprintf_s(line, ARRAYSIZE(line), _TRUNCATE, L"3D camera in use by %ls", who);
		} else {
			wcscpy_s(line, ARRAYSIZE(line), cst.sharing_enabled ? L"3D camera: not in use" : L"3D camera: sharing off");
		}
		AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
		AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, line);
		AppendMenuW(menu, MF_STRING | ((have && cst.started_streams > 0) ? MF_ENABLED : MF_GRAYED), IDM_CAMERA_STOP,
		            L"Stop camera sharing");
		AppendMenuW(menu, MF_STRING | ((!have || cst.sharing_enabled) ? MF_CHECKED : MF_UNCHECKED), IDM_CAMERA_SHARING,
		            L"Share the 3D camera with apps");
	}
	AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
	AppendMenuW(menu, MF_STRING | (s_config.start_on_login ? MF_CHECKED : MF_UNCHECKED),
	            IDM_START_ON_LOGIN, L"Start on Windows login");
	AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
	AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit DisplayXR Service");

	// Required for TrackPopupMenu to work from a background window
	SetForegroundWindow(hwnd);
	TrackPopupMenu(menu, TPM_BOTTOMALIGN | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, NULL);
	PostMessageW(hwnd, WM_NULL, 0, 0);

	DestroyMenu(menu);
}

//! Save config and notify the orchestrator.
static void
config_changed(void);

//! Tray menu mode write: the top-level `workspace` (back-compat) and the
//! active controller's per-controller entry move together, then save + apply.
static void
set_workspace_mode(enum service_child_mode mode)
{
	s_config.workspace = mode;
	service_config_sync_active_mode(&s_config, active_controller_id());
	config_changed();
}

static void
config_changed(void)
{
	service_config_save(&s_config);
	if (s_config_cb) {
		s_config_cb(&s_config);
	}
}


//! The service's one clean-shutdown request, from the tray thread: raise the
//! flag the IPC mainloop polls (it returns within one 50 ms tick and WinMain
//! tears down) and end the tray thread's message loop. Shared by the tray
//! "Exit" item and the session-end window below.
static void
request_service_exit(void)
{
	if (s_shutdown_cb) {
		s_shutdown_cb();
	}
	PostQuitMessage(0);
}


/*
 *
 * Display-processor status (ADR-045 R-e)
 *
 */

/*!
 * One line for the tray tooltip: which display processor is active, plus a
 * degraded reason when it is the fallback (why the better-ranked plug-in is
 * not active, in that plug-in's own words) or when the active plug-in reports
 * NO_DISPLAY. Names come from the plug-in registration (DisplayName); nothing
 * vendor-specific is known here. Never triggers discovery: it reads the
 * loader's records, which the IPC server's instance filled in.
 */
/*
 *
 * ADR-043 R3: camera in-use badge, prompt dialog, indicator refresh.
 *
 */

//! @p base with a red "recording" dot bottom-right (32bpp DIB, alpha kept).
static HICON
make_badged_icon(HICON base)
{
	ICONINFO ii;
	if (base == NULL || !GetIconInfo(base, &ii)) {
		return NULL;
	}
	BITMAP bm;
	HICON out = NULL;
	if (ii.hbmColor != NULL && GetObject(ii.hbmColor, sizeof(bm), &bm) != 0 && bm.bmWidth > 0 && bm.bmHeight > 0) {
		const int w = bm.bmWidth, h = bm.bmHeight;
		BITMAPINFO bi;
		ZeroMemory(&bi, sizeof(bi));
		bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
		bi.bmiHeader.biWidth = w;
		bi.bmiHeader.biHeight = -h; // top-down
		bi.bmiHeader.biPlanes = 1;
		bi.bmiHeader.biBitCount = 32;
		bi.bmiHeader.biCompression = BI_RGB;
		HDC dc = GetDC(NULL);
		uint32_t *px = NULL;
		HBITMAP color = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
		if (color != NULL && px != NULL) {
			// Copy the icon's colour bits (with alpha) into the DIB.
			HDC src = CreateCompatibleDC(dc);
			HGDIOBJ old = SelectObject(src, ii.hbmColor);
			GetDIBits(src, ii.hbmColor, 0, (UINT)h, px, &bi, DIB_RGB_COLORS);
			SelectObject(src, old);
			DeleteDC(src);
			// Red dot, radius ~ 28 % of the icon, bottom-right, opaque.
			const double r = w * 0.28, cx = w - r - 0.5, cy = h - r - 0.5;
			for (int y = 0; y < h; y++) {
				for (int x = 0; x < w; x++) {
					double dx = x - cx, dy = y - cy;
					if (dx * dx + dy * dy <= r * r) {
						px[y * w + x] = 0xFFE03030u; // A R G B (BGRA in memory)
					}
				}
			}
			ICONINFO ni = ii;
			ni.fIcon = TRUE;
			ni.hbmColor = color;
			out = CreateIconIndirect(&ni);
			DeleteObject(color);
		}
		ReleaseDC(NULL, dc);
	}
	if (ii.hbmColor != NULL) {
		DeleteObject(ii.hbmColor);
	}
	if (ii.hbmMask != NULL) {
		DeleteObject(ii.hbmMask);
	}
	return out;
}

//! Tray thread: re-read the camera status; swap icon + tooltip when it changed.
static void
update_camera_indicator(void)
{
	struct ipc_server_stereo_camera_status st;
	bool in_use = ipc_server_stereo_camera_get_status(&st) && st.started_streams > 0;
	if (in_use == s_camera_in_use) {
		return;
	}
	s_camera_in_use = in_use;
	if (s_icon_inuse == NULL && s_icon_base != NULL) {
		s_icon_inuse = make_badged_icon(s_icon_base);
	}
	s_nid.hIcon = in_use && s_icon_inuse != NULL ? s_icon_inuse : s_icon_base;
	s_nid.uFlags = NIF_ICON;
	Shell_NotifyIconW(NIM_MODIFY, &s_nid);
	s_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
	if (in_use) {
		// One balloon per transition: the user learns WHO started reading the camera.
		wchar_t who[256];
		MultiByteToWideChar(CP_UTF8, 0, st.consumers, -1, who, ARRAYSIZE(who));
		NOTIFYICONDATAW n = s_nid;
		n.uFlags = NIF_INFO;
		n.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
		if (st.share_streams > 0 && st.started_streams == st.share_streams) {
			wchar_t what[256];
			MultiByteToWideChar(CP_UTF8, 0, st.shares, -1, what, ARRAYSIZE(what));
			_snwprintf_s(n.szInfoTitle, ARRAYSIZE(n.szInfoTitle), _TRUNCATE, L"Sharing %ls", what);
			_snwprintf_s(n.szInfo, ARRAYSIZE(n.szInfo), _TRUNCATE, L"%ls is receiving what \u201c%ls\u201d shows.", who, what);
		} else {
			wcscpy_s(n.szInfoTitle, ARRAYSIZE(n.szInfoTitle), L"3D camera in use");
			_snwprintf_s(n.szInfo, ARRAYSIZE(n.szInfo), _TRUNCATE, L"%ls is receiving frames from the 3D camera.", who);
		}
		Shell_NotifyIconW(NIM_MODIFY, &n);
	}
}

//! Any thread (the manager's indicator provider): refresh on the tray thread.
static void
camera_indicator_changed(void *ctx)
{
	(void)ctx;
	if (s_tray_hwnd != NULL) {
		PostMessageW(s_tray_hwnd, WM_CAMERA_INDICATOR, 0, 0);
	}
}

//! A balloon to show on the tray thread (WM_CAMERA_NOTICE).
struct cam_notice
{
	wchar_t title[64];
	wchar_t body[256];
};

/*!
 * The manager's notice provider (IPC client thread, consent serialisation
 * held): spec §7.1.1 — a USER-level consent-delegation entry allowed @p exe
 * for the first time in this service run. Never blocks: format, post, return.
 */
static void
tray_camera_notice(void *ctx, const char *exe, const char *app_name)
{
	(void)ctx;
	if (s_tray_hwnd == NULL) {
		return;
	}
	struct cam_notice *n = (struct cam_notice *)calloc(1, sizeof(*n));
	if (n == NULL) {
		return;
	}
	const char *base = exe != NULL ? exe : "";
	for (const char *p = base; *p != '\0'; p++) {
		if (*p == '\\' || *p == '/') {
			base = p + 1;
		}
	}
	wchar_t wapp[128], wbase[128];
	MultiByteToWideChar(CP_UTF8, 0, app_name != NULL && app_name[0] ? app_name : "An app", -1, wapp,
	                    ARRAYSIZE(wapp));
	MultiByteToWideChar(CP_UTF8, 0, base[0] ? base : "?", -1, wbase, ARRAYSIZE(wbase));
	wcscpy_s(n->title, ARRAYSIZE(n->title), L"3D camera: per-user trust used");
	_snwprintf_s(n->body, ARRAYSIZE(n->body), _TRUNCATE,
	             L"“%ls” (%ls) got the 3D camera without a DisplayXR prompt, because a per-user setting "
	             L"trusts it to ask you itself. Remove: displayxr-cli camera untrust.",
	             wapp, wbase);
	if (!PostMessageW(s_tray_hwnd, WM_CAMERA_NOTICE, 0, (LPARAM)n)) {
		free(n);
	}
}

//! Tray thread: show (and free) a notice balloon.
static void
show_camera_notice(struct cam_notice *cn)
{
	if (cn == NULL) {
		return;
	}
	NOTIFYICONDATAW n = s_nid;
	n.uFlags = NIF_INFO;
	n.dwInfoFlags = NIIF_WARNING;
	wcscpy_s(n.szInfoTitle, ARRAYSIZE(n.szInfoTitle), cn->title);
	wcscpy_s(n.szInfo, ARRAYSIZE(n.szInfo), cn->body);
	Shell_NotifyIconW(NIM_MODIFY, &n);
	free(cn);
}

#define CAM_BTN_ALLOW 1
#define CAM_BTN_ONCE 2
#define CAM_BTN_DENY 3

static const char *
cam_answer_str(enum u_camera_consent_prompt_answer a)
{
	switch (a) {
	case U_CAMERA_CONSENT_PROMPT_ALLOW: return "Allow";
	case U_CAMERA_CONSENT_PROMPT_ALLOW_ONCE: return "Allow once";
	case U_CAMERA_CONSENT_PROMPT_DENY: return "Deny";
	case U_CAMERA_CONSENT_PROMPT_TIMEOUT: return "dismissed";
	default: return "unavailable";
	}
}

/*!
 * Tray thread: offer @p a as the answer to request @p gen. Only the first
 * transition out of PENDING counts; a late / double / stale answer is dropped
 * (never reaches the policy, so never the store) with one WARN.
 */
static void
cam_prompt_offer(uint64_t gen, enum u_camera_consent_prompt_answer a)
{
	AcquireSRWLockExclusive(&s_cam_lock);
	enum u_camera_consent_handoff_result r = u_camera_consent_handoff_answer(&s_cam_handoff, gen, a);
	if (r == U_CAMERA_CONSENT_HANDOFF_ACCEPTED && s_cam_done != NULL) {
		SetEvent(s_cam_done);
	}
	ReleaseSRWLockExclusive(&s_cam_lock);
	if (r != U_CAMERA_CONSENT_HANDOFF_ACCEPTED && a != U_CAMERA_CONSENT_PROMPT_TIMEOUT) {
		U_LOG_W("stereo camera: consent answer \"%s\" DROPPED, not stored — %s (prompt #%llu)",
		        cam_answer_str(a), u_camera_consent_handoff_result_str(r), (unsigned long long)gen);
	}
}

static LRESULT CALLBACK
cam_prompt_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	struct cam_prompt_req *req = (struct cam_prompt_req *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
	switch (msg) {
	case WM_COMMAND: {
		if (req == NULL) {
			return 0;
		}
		enum u_camera_consent_prompt_answer a;
		switch (LOWORD(wParam)) {
		case CAM_BTN_ALLOW: a = U_CAMERA_CONSENT_PROMPT_ALLOW; break;
		case CAM_BTN_ONCE: a = U_CAMERA_CONSENT_PROMPT_ALLOW_ONCE; break;
		case CAM_BTN_DENY: a = U_CAMERA_CONSENT_PROMPT_DENY; break;
		default: return 0;
		}
		cam_prompt_offer(req->gen, a);
		DestroyWindow(hwnd);
		return 0;
	}
	case WM_CLOSE:
		// Dismissed without an answer: refused now, asked again next time.
		if (req != NULL) {
			cam_prompt_offer(req->gen, U_CAMERA_CONSENT_PROMPT_TIMEOUT);
		}
		DestroyWindow(hwnd);
		return 0;
	case WM_NCDESTROY:
		// The dialog owns its request: free it with the window.
		SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
		if (s_cam_dlg == hwnd) {
			s_cam_dlg = NULL;
		}
		if (req != NULL) {
			if (req->font != NULL) {
				DeleteObject(req->font);
			}
			free(req);
		}
		return DefWindowProcW(hwnd, msg, wParam, lParam);
	case WM_CTLCOLORSTATIC: return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
	default: return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}

//! Tray thread: close the dialog on screen if it belongs to request @p gen or an older one.
static void
cam_prompt_close(uint64_t gen)
{
	if (s_cam_dlg == NULL) {
		return;
	}
	struct cam_prompt_req *req = (struct cam_prompt_req *)GetWindowLongPtrW(s_cam_dlg, GWLP_USERDATA);
	if (req == NULL || req->gen <= gen) {
		DestroyWindow(s_cam_dlg); // WM_NCDESTROY frees req and clears s_cam_dlg
	}
}

/*!
 * Tray thread: show the consent dialog ("<app> wants to use the 3D camera").
 * Takes ownership of @p req (heap).
 */
static void
cam_prompt_show(struct cam_prompt_req *req)
{
	// The requester may have given up while this message sat in the queue
	// (a busy tray thread): never show a prompt nobody is waiting for.
	AcquireSRWLockShared(&s_cam_lock);
	bool pending = u_camera_consent_handoff_is_pending(&s_cam_handoff, req->gen);
	ReleaseSRWLockShared(&s_cam_lock);
	if (!pending) {
		U_LOG_W("stereo camera: consent prompt #%llu not shown — its request already ended",
		        (unsigned long long)req->gen);
		free(req);
		return;
	}
	// A leftover dialog belongs to an older request: it must not stay up
	// looking like this one (its answer would be dropped anyway).
	cam_prompt_close(req->gen);

	static bool registered = false;
	HINSTANCE hi = GetModuleHandleW(NULL);
	if (!registered) {
		WNDCLASSEXW wc = {0};
		wc.cbSize = sizeof(wc);
		wc.lpfnWndProc = cam_prompt_wnd_proc;
		wc.hInstance = hi;
		// IDC_ARROW is the ANSI-typed MAKEINTRESOURCE in this non-UNICODE build (MSVC C4133 with the W call).
		wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512)); // IDC_ARROW
		wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
		wc.lpszClassName = L"DisplayXRCameraConsent";
		wc.hIcon = s_icon_base;
		RegisterClassExW(&wc);
		registered = true;
	}
	UINT dpi = GetDpiForSystem();
#define DP(v) MulDiv((v), (int)dpi, 96)
	int w = DP(460), h = DP(190);
	RECT wa;
	SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
	int x = wa.left + ((wa.right - wa.left) - w) / 2;
	int y = wa.top + ((wa.bottom - wa.top) - h) / 2;
	HWND dlg = CreateWindowExW(WS_EX_TOPMOST | WS_EX_DLGMODALFRAME, L"DisplayXRCameraConsent", L"DisplayXR",
	                           WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, x, y, w, h, NULL, NULL, hi, NULL);
	if (dlg == NULL) {
		cam_prompt_offer(req->gen, U_CAMERA_CONSENT_PROMPT_UNAVAILABLE);
		free(req);
		return;
	}
	SetWindowLongPtrW(dlg, GWLP_USERDATA, (LONG_PTR)req);
	HFONT font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
	NONCLIENTMETRICSW ncm = {sizeof(ncm)};
	HFONT ui_font = NULL;
	if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
		ui_font = CreateFontIndirectW(&ncm.lfMessageFont);
		font = ui_font != NULL ? ui_font : font;
	}
	req->font = ui_font; // deleted with the dialog (WM_NCDESTROY)
	HWND t = CreateWindowExW(0, L"STATIC", req->title, WS_CHILD | WS_VISIBLE, DP(16), DP(14), DP(420), DP(22), dlg,
	                         NULL, hi, NULL);
	HWND b = CreateWindowExW(0, L"STATIC", req->body, WS_CHILD | WS_VISIBLE, DP(16), DP(42), DP(420), DP(56), dlg,
	                         NULL, hi, NULL);
	HWND deny = CreateWindowExW(0, L"BUTTON", L"Deny", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, DP(16),
	                            DP(108), DP(110), DP(30), dlg, (HMENU)(INT_PTR)CAM_BTN_DENY, hi, NULL);
	HWND once = NULL;
	if (!req->no_once) {
		once = CreateWindowExW(0, L"BUTTON", L"Allow once", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, DP(206),
		                       DP(108), DP(110), DP(30), dlg, (HMENU)(INT_PTR)CAM_BTN_ONCE, hi, NULL);
	}
	HWND allow = CreateWindowExW(0, L"BUTTON", L"Allow", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
	                             DP(326), DP(108), DP(110), DP(30), dlg, (HMENU)(INT_PTR)CAM_BTN_ALLOW, hi, NULL);
	HWND ctls[] = {t, b, deny, once, allow};
	for (size_t i = 0; i < ARRAYSIZE(ctls); i++) {
		if (ctls[i] != NULL) {
			SendMessageW(ctls[i], WM_SETFONT, (WPARAM)font, TRUE);
		}
	}
#undef DP
	s_cam_dlg = dlg;
	ShowWindow(dlg, SW_SHOWNORMAL);
	SetForegroundWindow(dlg);
	SetFocus(allow);
}

/*!
 * The manager's prompt provider (IPC client thread): hand the request to the
 * tray thread, wait for the answer or the timeout, then settle the hand-off
 * under s_cam_lock (#1842): from that point no click can answer this request
 * any more — a late one is dropped by cam_prompt_offer, never returned to the
 * policy, so never stored — and ask the tray thread to close the dialog.
 * Nothing here waits on the tray thread (PostMessage only), and the tray owns
 * the request text, so a busy tray thread can delay the dialog but never make
 * it touch freed memory or answer a different request.
 */
static enum u_camera_consent_prompt_answer
tray_prompt_ask(struct cam_prompt_req *req, uint32_t timeout_ms);

//! The file name of @p path (either separator); "" for NULL.
static const char *
tray_base_name(const char *path)
{
	const char *base = path != NULL ? path : "";
	for (const char *p = base; *p != '\0'; p++) {
		if (*p == '\\' || *p == '/') {
			base = p + 1;
		}
	}
	return base;
}

static enum u_camera_consent_prompt_answer
tray_camera_prompt(void *ctx, const char *exe, const char *app_name, long pid, uint32_t timeout_ms)
{
	(void)ctx;
	if (s_tray_hwnd == NULL) {
		return U_CAMERA_CONSENT_PROMPT_UNAVAILABLE;
	}
	struct cam_prompt_req *req = (struct cam_prompt_req *)calloc(1, sizeof(*req));
	if (req == NULL) {
		return U_CAMERA_CONSENT_PROMPT_UNAVAILABLE;
	}
	const char *base = tray_base_name(exe);
	wchar_t wapp[128], wbase[256];
	MultiByteToWideChar(CP_UTF8, 0, app_name != NULL && app_name[0] ? app_name : "An app", -1, wapp, ARRAYSIZE(wapp));
	MultiByteToWideChar(CP_UTF8, 0, base[0] ? base : "the app", -1, wbase, ARRAYSIZE(wbase));
	_snwprintf_s(req->title, ARRAYSIZE(req->title), _TRUNCATE, L"\u201c%ls\u201d wants to use the 3D camera", wapp);
	_snwprintf_s(req->body, ARRAYSIZE(req->body), _TRUNCATE,
	             L"%ls (pid %ld) will receive frames from the display\u2019s stereo camera. You can stop it at any "
	             L"time from the DisplayXR tray menu.",
	             wbase, pid);
	return tray_prompt_ask(req, timeout_ms);
}

/*!
 * ADR-061: the share prompt provider (Deny / Allow only). Same dialog and
 * hand-off as the camera prompt, so one dialog at a time and a late click is
 * dropped the same way.
 */
static enum u_camera_consent_prompt_answer
tray_share_prompt(
    void *ctx, const char *consumer_exe, long consumer_pid, const char *app_name, const char *app_exe, uint32_t timeout_ms)
{
	(void)ctx;
	if (s_tray_hwnd == NULL) {
		return U_CAMERA_CONSENT_PROMPT_UNAVAILABLE;
	}
	struct cam_prompt_req *req = (struct cam_prompt_req *)calloc(1, sizeof(*req));
	if (req == NULL) {
		return U_CAMERA_CONSENT_PROMPT_UNAVAILABLE;
	}
	req->no_once = true;
	const char *consumer = tray_base_name(consumer_exe);
	const char *app = app_name != NULL && app_name[0] ? app_name : tray_base_name(app_exe);
	wchar_t wapp[128], wconsumer[256];
	MultiByteToWideChar(CP_UTF8, 0, app[0] ? app : "this app", -1, wapp, ARRAYSIZE(wapp));
	MultiByteToWideChar(CP_UTF8, 0, consumer[0] ? consumer : "an app", -1, wconsumer, ARRAYSIZE(wconsumer));
	_snwprintf_s(req->title, ARRAYSIZE(req->title), _TRUNCATE, L"Share \u201c%ls\u201d with %ls?", wapp, wconsumer);
	_snwprintf_s(req->body, ARRAYSIZE(req->body), _TRUNCATE,
	             L"%ls (pid %ld) will receive what \u201c%ls\u201d shows, in 3D. You can stop it at any time from "
	             L"the DisplayXR tray menu.",
	             wconsumer, consumer_pid, wapp);
	return tray_prompt_ask(req, timeout_ms);
}

//! Hand @p req (heap, ours) to the tray thread and wait; see the comment on tray_camera_prompt.
static enum u_camera_consent_prompt_answer
tray_prompt_ask(struct cam_prompt_req *req, uint32_t timeout_ms)
{
	HANDLE done = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (done == NULL) {
		free(req);
		return U_CAMERA_CONSENT_PROMPT_UNAVAILABLE;
	}

	AcquireSRWLockExclusive(&s_cam_lock);
	uint64_t gen = u_camera_consent_handoff_begin(&s_cam_handoff);
	s_cam_done = done;
	ReleaseSRWLockExclusive(&s_cam_lock);
	req->gen = gen;

	bool posted = PostMessageW(s_tray_hwnd, WM_CAMERA_PROMPT, 0, (LPARAM)req) != 0;
	if (!posted) {
		free(req); // the tray never got it
	} else {
		WaitForSingleObject(done, timeout_ms);
	}

	// Settle: PENDING -> TIMED_OUT here, unless a button got there first.
	AcquireSRWLockExclusive(&s_cam_lock);
	enum u_camera_consent_prompt_answer a = u_camera_consent_handoff_finish(&s_cam_handoff, gen);
	s_cam_done = NULL;
	ReleaseSRWLockExclusive(&s_cam_lock);
	CloseHandle(done);

	if (!posted) {
		return U_CAMERA_CONSENT_PROMPT_UNAVAILABLE;
	}
	if (a == U_CAMERA_CONSENT_PROMPT_TIMEOUT) {
		U_LOG_W(
		    "stereo camera: consent prompt #%llu ended without an answer (%u ms timeout or dismissed); "
		    "closing it, a later click is dropped",
		    (unsigned long long)gen, timeout_ms);
	}
	// Close (or no-op) on the tray thread. Posted after WM_CAMERA_PROMPT, so
	// it is handled after the dialog was (or was not) shown.
	PostMessageW(s_tray_hwnd, WM_CAMERA_PROMPT_CLOSE, (WPARAM)gen, 0);
	return a;
}

static void
build_status_line(char *out, size_t cap)
{
	struct target_plugin_status st[16];
	int n = target_plugin_get_status(st, 16);
	const struct target_plugin_status *active = NULL;
	const struct target_plugin_status *best_other = NULL;
	for (int i = 0; i < n; i++) {
		if (st[i].result == TARGET_PLUGIN_RESULT_ACTIVE) {
			active = &st[i];
		} else if (!st[i].fallback && st[i].result != TARGET_PLUGIN_RESULT_NOT_ATTEMPTED &&
		           (best_other == NULL || st[i].probe_order < best_other->probe_order)) {
			best_other = &st[i];
		}
	}

	if (active == NULL) {
		snprintf(out, cap, "%s", n == 0 ? "Display: starting" : "Display: no display processor");
		return;
	}
	const char *name = active->display_name[0] != '\0' ? active->display_name : active->id;

	if (active->fallback) {
		if (best_other == NULL) {
			snprintf(out, cap, "Display: %s (no 3D display plug-in)", name);
			return;
		}
		const char *other = best_other->display_name[0] != '\0' ? best_other->display_name : best_other->id;
		if (best_other->platform_state != XRT_PLUGIN_PLATFORM_STATE_UNKNOWN) {
			snprintf(out, cap, "Display: %s. %s: %s%s%s", name, other,
			         target_plugin_platform_state_str(best_other->platform_state),
			         best_other->hint[0] != '\0' ? " - " : "", best_other->hint);
		} else {
			snprintf(out, cap, "Display: %s. %s: %s", name, other,
			         target_plugin_load_result_str(best_other->result));
		}
		return;
	}

	if (active->platform_state == XRT_PLUGIN_PLATFORM_STATE_NO_DISPLAY) {
		snprintf(out, cap, "Display: %s: NO_DISPLAY%s%s", name, active->hint[0] != '\0' ? " - " : "",
		         active->hint);
		return;
	}
	// ADR-045 Amendment 2026-11-22: short, the details are in the menu.
	snprintf(out, cap, "Display: %s%s", name,
	         active->remedy.update_required      ? " (update required)"
	         : active->remedy.update_recommended ? " (update recommended)"
	                                             : "");
}

static void
update_status_tooltip(void)
{
	char line[192];
	build_status_line(line, sizeof(line));

	wchar_t wline[192];
	if (MultiByteToWideChar(CP_UTF8, 0, line, -1, wline, ARRAYSIZE(wline)) == 0) {
		wline[0] = L'\0';
	}
	// ADR-043 R3 §7.3: the camera line names the consumers while any stream runs.
	wchar_t wcam[128] = L"";
	struct ipc_server_stereo_camera_status cst;
	if (ipc_server_stereo_camera_get_status(&cst) && cst.started_streams > 0) {
		wchar_t who[96];
		const bool share_only = cst.share_streams > 0 && cst.started_streams == cst.share_streams;
		MultiByteToWideChar(CP_UTF8, 0, share_only ? cst.shares : cst.consumers, -1, who, ARRAYSIZE(who));
		_snwprintf_s(wcam, ARRAYSIZE(wcam), _TRUNCATE, share_only ? L"\nSharing %ls%ls" : L"\n3D camera in use by %ls%ls", who,
		             cst.locked ? L" (suspended: locked)" : L"");
	}
	// Display dashboard phase 8: the configured launch combo, when a workspace
	// controller is registered and has one.
	wchar_t wkey[64] = L"";
	{
		const char *combo =
		    service_orchestrator_is_workspace_available() ? service_orchestrator_get_launch_hotkey() : "";
		wchar_t wcombo[48] = L"";
		if (combo != NULL && combo[0] != '\0' &&
		    MultiByteToWideChar(CP_UTF8, 0, combo, -1, wcombo, ARRAYSIZE(wcombo)) != 0) {
			_snwprintf_s(wkey, ARRAYSIZE(wkey), _TRUNCATE, L"\nWorkspace: %ls", wcombo);
		}
	}
	wchar_t tip[ARRAYSIZE(s_nid.szTip)];
	_snwprintf_s(tip, ARRAYSIZE(tip), _TRUNCATE, L"DisplayXR Service\n%ls%ls%ls", wline, wkey, wcam);
	if (wcscmp(tip, s_nid.szTip) == 0) {
		return;
	}
	wcscpy_s(s_nid.szTip, ARRAYSIZE(s_nid.szTip), tip);
	s_nid.uFlags = NIF_TIP;
	Shell_NotifyIconW(NIM_MODIFY, &s_nid);
	s_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
}


/*
 *
 * Session-end window (Restart Manager, logoff, shutdown)
 *
 */

/*!
 * Exit budget after a session-end / Restart Manager close request. Teardown
 * normally finishes in well under a second, but it does not join the per-client
 * IPC threads and calls into the vendor DP, so it is not provably bounded.
 * Restart Manager force-terminates an application that has not exited 30 s
 * after the request (RmShutdown docs), and an installer that did NOT pass
 * RmForceShutdown just fails instead; stay well inside that window so the
 * files an installer is waiting on are always released by process exit.
 */
#define SESSION_END_EXIT_BUDGET_MS 20000

static DWORD WINAPI
session_end_backstop_thread(LPVOID param)
{
	(void)param;
	Sleep(SESSION_END_EXIT_BUDGET_MS);
	U_LOG_W("Session-end: clean shutdown did not finish within %d ms; terminating the process.",
	        SESSION_END_EXIT_BUDGET_MS);
	TerminateProcess(GetCurrentProcess(), 0);
	return 0;
}

//! A session-end request (WM_ENDSESSION or WM_CLOSE) arrived: take the normal
//! exit path once, and arm the bounded backstop.
static void
session_end_request_exit(const char *what, LPARAM lParam)
{
	static bool requested = false;
	if (requested) {
		return;
	}
	requested = true;

	U_LOG_W("%s received (lParam=0x%llx%s); shutting down cleanly (Restart Manager / session end).", what,
	        (unsigned long long)lParam, (lParam & ENDSESSION_CLOSEAPP) ? " ENDSESSION_CLOSEAPP" : "");

	HANDLE t = CreateThread(NULL, 0, session_end_backstop_thread, NULL, 0, NULL);
	if (t != NULL) {
		CloseHandle(t);
	}

	request_service_exit();
}

/*!
 * Hidden top-level window. It exists only so the service is a closeable
 * Restart Manager application: RM (and logoff/shutdown) deliver
 * WM_QUERYENDSESSION / WM_ENDSESSION / WM_CLOSE to top-level windows, and the
 * tray window is message-only (HWND_MESSAGE), which receives none of them.
 * Without this window the only top-level windows are incidental ones (a GPU
 * driver's dummy window, the IME window) whose default handling never ends the
 * process, so only a forced shutdown (TerminateProcess) could close it. Never
 * shown.
 */
static LRESULT CALLBACK
session_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg) {
	case WM_QUERYENDSESSION:
		// Always agree. Must answer within RM's 5 s per-message timeout: no
		// UI, no waits.
		//
		// A Restart Manager close request (ENDSESSION_CLOSEAPP: an installer
		// needs a file we hold) is acted on HERE, not on WM_ENDSESSION. RM
		// walks every top-level window of the process, and a vendor library
		// loaded into it can own one on a thread that never pumps messages
		// (hardware-verified: a 2D-to-3D conversion module's hidden GL
		// window). RM then never gets past the query round, WM_ENDSESSION is
		// never sent, and a forced shutdown ends in TerminateProcess with no
		// restart. The query is the one signal that always arrives; the
		// service has no unsaved state, and if another application vetoes
		// the shutdown the next client simply starts the service again.
		// A logoff/shutdown query (no CLOSEAPP) still waits for WM_ENDSESSION.
		if (lParam & ENDSESSION_CLOSEAPP) {
			session_end_request_exit("WM_QUERYENDSESSION", lParam);
		}
		return TRUE;

	case WM_ENDSESSION:
		// wParam FALSE = the session is not ending after all (someone vetoed).
		if (wParam) {
			session_end_request_exit("WM_ENDSESSION", lParam);
		}
		return 0;

	case WM_CLOSE:
		// RM sends WM_CLOSE to an app that did not exit on WM_ENDSESSION, and
		// `taskkill` without /F sends it too: same clean exit.
		session_end_request_exit("WM_CLOSE", lParam);
		return 0;

	// ADR-045 R-c: world events re-evaluate display-processor selection. Both
	// are broadcast only to TOP-LEVEL windows, which is why they land here and
	// not on the message-only tray window. The request only flags the IPC
	// server's debounced worker; the refresh never runs on this thread.
	case WM_DISPLAYCHANGE: ipc_server_request_display_reprobe("display change"); return 0;

	case WM_DEVICECHANGE:
		if (wParam == DBT_DEVNODES_CHANGED) {
			ipc_server_request_display_reprobe("device change");
		}
		return TRUE;

	// ADR-043 R3 §7.2: a locked / disconnected / switched-away session gets no
	// camera frames. Registered with WTSRegisterSessionNotification below.
	case WM_WTSSESSION_CHANGE:
		switch (wParam) {
		case WTS_SESSION_LOCK: ipc_server_stereo_camera_set_session_locked(true, "WTS_SESSION_LOCK"); break;
		case WTS_CONSOLE_DISCONNECT:
			ipc_server_stereo_camera_set_session_locked(true, "WTS_CONSOLE_DISCONNECT");
			break;
		case WTS_REMOTE_DISCONNECT:
			ipc_server_stereo_camera_set_session_locked(true, "WTS_REMOTE_DISCONNECT");
			break;
		case WTS_SESSION_UNLOCK: ipc_server_stereo_camera_set_session_locked(false, "WTS_SESSION_UNLOCK"); break;
		case WTS_CONSOLE_CONNECT: ipc_server_stereo_camera_set_session_locked(false, "WTS_CONSOLE_CONNECT"); break;
		case WTS_REMOTE_CONNECT: ipc_server_stereo_camera_set_session_locked(false, "WTS_REMOTE_CONNECT"); break;
		default: break;
		}
		return 0;

	default: return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}


/*
 *
 * Window procedure
 *
 */

static LRESULT CALLBACK
tray_wnd_proc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg) {
	case WM_TRAYICON:
		if (LOWORD(lParam) == WM_RBUTTONUP) {
			show_context_menu(hwnd);
		}
		return 0;

	case WM_COMMAND: {
		UINT cmd_id = LOWORD(wParam);

		// Published-action range — controller defined the menu via
		// HKLM\Software\DisplayXR\WorkspaceControllers\<id>\Actions\*.
		if (cmd_id >= IDM_WORKSPACE_ACTION_BASE && cmd_id <= IDM_WORKSPACE_ACTION_END) {
			const struct workspace_controller_entry *entry =
			    service_orchestrator_get_workspace_entry();
			int idx = (int)(cmd_id - IDM_WORKSPACE_ACTION_BASE);
			if (entry == NULL || idx < 0 || idx >= entry->n_actions) {
				return 0;
			}
			const struct workspace_controller_action *a = &entry->actions[idx];

			enum service_child_mode mode;
			if (lifecycle_type_to_mode(a->type, &mode)) {
				set_workspace_mode(mode);
			} else if (strncmp(a->type, "controller:", 11) == 0) {
				service_orchestrator_dispatch_controller_action(a->type + 11);
			}
			// Unknown / "separator" types: silent no-op (separators are
			// not click targets; unknowns are forward-compat for V2.x).
			return 0;
		}

		switch (cmd_id) {
		// Workspace mode radio group — fallback path when the active
		// controller did not publish an Actions list.
		case IDM_WORKSPACE_ENABLE: set_workspace_mode(SERVICE_CHILD_ENABLE); break;
		case IDM_WORKSPACE_AUTO: set_workspace_mode(SERVICE_CHILD_AUTO); break;
		case IDM_WORKSPACE_DISABLE: set_workspace_mode(SERVICE_CHILD_DISABLE); break;

		// Open the DXR Dashboard
		case IDM_DASHBOARD: launch_dashboard(); break;
		case IDM_PLATFORM_REMEDY: open_platform_remedy(); break;

		// Start on login toggle
		case IDM_START_ON_LOGIN:
			s_config.start_on_login = !s_config.start_on_login;
			config_changed();
			break;

		// ADR-043 R3: the user kill switch and the persistent sharing toggle.
		case IDM_CAMERA_STOP: ipc_server_stereo_camera_stop_all("tray: Stop camera sharing"); break;
		case IDM_CAMERA_SHARING: {
			struct ipc_server_stereo_camera_status cst;
			bool on = ipc_server_stereo_camera_get_status(&cst) ? cst.sharing_enabled : true;
			ipc_server_stereo_camera_set_sharing(!on, "tray: Share the 3D camera with apps");
			break;
		}

		// Exit
		case IDM_EXIT: request_service_exit(); break;
		}
		return 0;
	}

	case WM_CAMERA_PROMPT: cam_prompt_show((struct cam_prompt_req *)lParam); return 0;

	case WM_CAMERA_PROMPT_CLOSE: cam_prompt_close((uint64_t)wParam); return 0;

	case WM_CAMERA_NOTICE: show_camera_notice((struct cam_notice *)lParam); return 0;

	case WM_CAMERA_INDICATOR:
		update_camera_indicator();
		update_status_tooltip();
		return 0;

	case WM_TIMER:
		if (wParam == TRAY_STATUS_TIMER_ID) {
			update_camera_indicator();
			update_status_tooltip();
		}
		return 0;

	case WM_SETTINGCHANGE:
		// Windows theme changed — swap tray icon to match (and rebuild the badge)
		s_icon_base = load_theme_icon();
		if (s_icon_inuse != NULL) {
			DestroyIcon(s_icon_inuse);
			s_icon_inuse = NULL;
		}
		s_camera_in_use = !s_camera_in_use; // force the swap below to re-pick
		s_nid.hIcon = s_icon_base;
		Shell_NotifyIconW(NIM_MODIFY, &s_nid);
		update_camera_indicator();
		return 0;

	case WM_DESTROY:
		KillTimer(hwnd, TRAY_STATUS_TIMER_ID);
		Shell_NotifyIconW(NIM_DELETE, &s_nid);
		PostQuitMessage(0);
		return 0;

	default: return DefWindowProcW(hwnd, msg, wParam, lParam);
	}
}


/*
 *
 * Tray thread
 *
 */

static DWORD WINAPI
tray_thread_body(LPVOID param)
{
	(void)param;

	const wchar_t *cls_name = L"DisplayXRServiceTray";

	WNDCLASSEXW wcex = {0};
	wcex.cbSize = sizeof(WNDCLASSEXW);
	wcex.lpfnWndProc = tray_wnd_proc;
	wcex.hInstance = GetModuleHandleW(NULL);
	wcex.lpszClassName = cls_name;
	RegisterClassExW(&wcex);

	s_tray_hwnd = CreateWindowExW(0, cls_name, L"DisplayXR Service Tray", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL,
	                              GetModuleHandleW(NULL), NULL);

	if (!s_tray_hwnd) {
		SetEvent(s_ready_event);
		return 1;
	}

	// Hidden top-level session-end window on this same thread (its messages
	// are pumped by the loop below). Best-effort: without it the service still
	// runs, it just cannot be closed by Restart Manager except by force.
	WNDCLASSEXW session_wcex = {0};
	session_wcex.cbSize = sizeof(WNDCLASSEXW);
	session_wcex.lpfnWndProc = session_wnd_proc;
	session_wcex.hInstance = GetModuleHandleW(NULL);
	session_wcex.lpszClassName = L"DisplayXRServiceSession";
	RegisterClassExW(&session_wcex);
	HWND session_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, session_wcex.lpszClassName, L"DisplayXR Service",
	                                    WS_POPUP, 0, 0, 0, 0, NULL, NULL, GetModuleHandleW(NULL), NULL);
	if (!session_hwnd) {
		U_LOG_W(
		    "Could not create the session-end window (error %lu); Restart Manager can only force-close "
		    "the service.",
		    GetLastError());
	} else if (!WTSRegisterSessionNotification(session_hwnd, NOTIFY_FOR_THIS_SESSION)) {
		U_LOG_W("WTSRegisterSessionNotification failed (error %lu): the 3D camera will not suspend on lock",
		        GetLastError());
	}
	// A remote (RDP) session has no local user in front of the camera.
	if (GetSystemMetrics(SM_REMOTESESSION) != 0) {
		ipc_server_stereo_camera_set_session_locked(true, "SM_REMOTESESSION at start");
	}

	// Set up the tray icon
	ZeroMemory(&s_nid, sizeof(s_nid));
	s_nid.cbSize = sizeof(NOTIFYICONDATAW);
	s_nid.hWnd = s_tray_hwnd;
	s_nid.uID = 1;
	s_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
	s_nid.uCallbackMessage = WM_TRAYICON;
	wcscpy_s(s_nid.szTip, ARRAYSIZE(s_nid.szTip), L"DisplayXR Service");

	// Load theme-appropriate icon (black for light taskbar, white for dark)
	s_icon_base = load_theme_icon();
	s_nid.hIcon = s_icon_base;

	Shell_NotifyIconW(NIM_ADD, &s_nid);

	// ADR-045 R-e: keep the tooltip's display-processor line current (cheap:
	// reads the loader's records + one platform-state query).
	SetTimer(s_tray_hwnd, TRAY_STATUS_TIMER_ID, TRAY_STATUS_PERIOD_MS, NULL);

	// Signal that we're ready
	SetEvent(s_ready_event);

	// Message loop
	MSG msg;
	while (GetMessageW(&msg, NULL, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}

	return 0;
}


// #950: the tray thread hosts the message pump, the launch-hotkey hook and the
// orchestrator spawn path; an exception escaping it is recorded ([TERMINATE])
// before it propagates exactly as before.
static void *
tray_thread_body_adapter(void *p)
{
	return (void *)(uintptr_t)tray_thread_body((LPVOID)p);
}

static DWORD WINAPI
tray_thread_func(LPVOID param)
{
	return (DWORD)(uintptr_t)u_crash_guard_run("tray", tray_thread_body_adapter, (void *)param);
}

/*
 *
 * Public API
 *
 */

bool
service_tray_init(service_tray_shutdown_cb shutdown_cb,
                  service_tray_config_change_cb config_cb,
                  const struct service_config *initial_cfg)
{
	s_shutdown_cb = shutdown_cb;
	s_config_cb = config_cb;
	if (initial_cfg) {
		s_config = *initial_cfg;
	} else {
		s_config.workspace = SERVICE_CHILD_AUTO;
		s_config.start_on_login = true;
	}

	s_ready_event = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (!s_ready_event) {
		return false;
	}

	s_tray_thread = CreateThread(NULL, 0, tray_thread_func, NULL, 0, NULL);
	if (!s_tray_thread) {
		CloseHandle(s_ready_event);
		s_ready_event = NULL;
		return false;
	}

	// Wait for the tray thread to finish initialization (up to 5 seconds)
	WaitForSingleObject(s_ready_event, 5000);
	CloseHandle(s_ready_event);
	s_ready_event = NULL;

	// ADR-045 R-c: plug-in registration changes re-probe selection — watched
	// by the service's one component-policy thread since #2051
	// (service_component_watch.c, subscribed in main.c), not here.

	// ADR-043 R3: the stereo camera's consent prompt + in-use indicator live on
	// this tray. Registered before ipc_server_main creates the camera manager
	// (process-wide providers, not per manager).
	if (s_tray_hwnd != NULL) {
		ipc_server_stereo_camera_set_prompt_provider(tray_camera_prompt, NULL);
		ipc_server_stereo_camera_set_share_prompt_provider(tray_share_prompt, NULL);
		ipc_server_stereo_camera_set_indicator_provider(camera_indicator_changed, NULL);
		ipc_server_stereo_camera_set_notice_provider(tray_camera_notice, NULL);
	}

	return s_tray_hwnd != NULL;
}

void
service_tray_cleanup(void)
{
	if (s_tray_hwnd) {
		// Tell the tray thread to exit
		PostMessageW(s_tray_hwnd, WM_DESTROY, 0, 0);
	}

	if (s_tray_thread) {
		WaitForSingleObject(s_tray_thread, 5000);
		CloseHandle(s_tray_thread);
		s_tray_thread = NULL;
	}

	s_tray_hwnd = NULL;
}

void *
service_tray_get_hwnd(void)
{
	return (void *)s_tray_hwnd;
}

void
service_tray_show_warning(const char *title, const char *body)
{
	if (s_tray_hwnd == NULL || title == NULL || body == NULL) {
		return;
	}
	struct cam_notice *n = (struct cam_notice *)calloc(1, sizeof(*n));
	if (n == NULL) {
		return;
	}
	// A string cut short by the buffer returns 0 and may leave it unterminated.
	MultiByteToWideChar(CP_UTF8, 0, title, -1, n->title, ARRAYSIZE(n->title));
	n->title[ARRAYSIZE(n->title) - 1] = L'\0';
	MultiByteToWideChar(CP_UTF8, 0, body, -1, n->body, ARRAYSIZE(n->body));
	n->body[ARRAYSIZE(n->body) - 1] = L'\0';
	if (!PostMessageW(s_tray_hwnd, WM_CAMERA_NOTICE, 0, (LPARAM)n)) {
		free(n);
	}
}

void
service_tray_set_config(const struct service_config *cfg)
{
	if (cfg != NULL) {
		s_config = *cfg;
	}
	update_status_tooltip();
}
