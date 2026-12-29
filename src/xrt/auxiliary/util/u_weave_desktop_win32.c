// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The Windows desktop behind u_weave_desktop: see the header.
 * @ingroup aux_util
 *
 * The window facts and the event set are those of the per-window tracker
 * (u_window_visibility_win32.c); what differs is that one thread serves every
 * woven window, that windows of the same process do cover each other (two
 * windows of one browser), and that the answer is a region, not a yes / no.
 */

#include "util/u_weave_desktop_win32.h"
#include "util/u_logging.h"
#include "os/os_time.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwmapi.h>
#include <shellapi.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif
#ifndef DWMWA_EXTENDED_FRAME_BOUNDS
#define DWMWA_EXTENDED_FRAME_BOUNDS 9
#endif
#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif
#ifndef EVENT_OBJECT_CLOAKED
#define EVENT_OBJECT_CLOAKED 0x8017
#endif
#ifndef EVENT_OBJECT_UNCLOAKED
#define EVENT_OBJECT_UNCLOAKED 0x8018
#endif
#ifndef ABS_AUTOHIDE
#define ABS_AUTOHIDE 0x1
#endif
#ifndef ABM_GETSTATE
#define ABM_GETSTATE 0x4
#endif

#ifdef _MSC_VER
#define WDW_THREAD_LOCAL __declspec(thread)
#else
#define WDW_THREAD_LOCAL __thread
#endif

#define WDW_MS_NS (1000ull * 1000ull)
#define WDW_MAX_HOOKS 8
//! Most top-level windows looked at per read of the stack.
#define WDW_MAX_WALK 2048
//! Process-name cache size and lifetime (pid reuse).
#define WDW_PID_CACHE 32
#define WDW_PID_CACHE_TTL_NS (10ull * 1000ull * 1000ull * 1000ull)

typedef UINT_PTR(WINAPI *wdw_appbar_fn)(DWORD, PAPPBARDATA);
typedef HANDLE wdw_dpi_context_t;
typedef wdw_dpi_context_t(WINAPI *wdw_set_thread_dpi_fn)(wdw_dpi_context_t);
#define WDW_DPI_PER_MONITOR_AWARE_V2 ((wdw_dpi_context_t)(intptr_t)-4)

struct wdw_pid_entry
{
	DWORD pid;
	char name[MAX_PATH];
};

//! A registered window, as the thread copies it out from under the lock.
struct wdw_target
{
	uint64_t owner;
	HWND hwnd;
	struct u_wd_window_facts facts;
};

struct u_weave_desktop_win32
{
	u_wdw_change_fn on_change;
	void *userdata;

	//! Guards @ref wd, @ref stack, @ref stack_count, @ref stack_known, @ref hold, @ref window_count.
	SRWLOCK lock;
	struct u_weave_desktop *wd;
	struct u_wd_stack_entry stack[U_WD_MAX_STACK];
	size_t stack_count;
	bool stack_known;
	bool hold;
	uint32_t window_count;
	uint64_t reported_generation; //!< the generation the callback last spoke for
	uint64_t call_back_ns;        //!< u_wdw_call_back_at; 0 = none. Guarded by @ref lock.

	HANDLE stop_event;
	HANDLE wake_event; //!< auto-reset: look now
	HANDLE thread;

	// The thread's own state below.
	bool movesize_active;
	uint64_t movesize_since_ns;
	uint64_t kick_ns; //!< an event asked for a look no later than this; 0 = none
	HWINEVENTHOOK hooks[WDW_MAX_HOOKS];
	uint32_t hook_count;
	HMODULE shell32;
	wdw_appbar_fn appbar;
	int taskbar_auto_hide; //!< -1 = not asked in this read
	struct wdw_pid_entry pids[WDW_PID_CACHE];
	uint32_t pid_count;
	uint64_t pid_cache_ns;
	struct wdw_target targets[U_WD_MAX_WINDOWS];
	uint32_t target_count;
	struct u_wd_stack_entry scratch[U_WD_MAX_STACK];
	size_t scratch_count;
	bool scratch_overflow;
	uint32_t roots_left;
};

//! The tracker served by this thread (a WinEvent callback carries no user data).
static WDW_THREAD_LOCAL struct u_weave_desktop_win32 *t_wdw = NULL;

/*
 *
 * Window facts.
 *
 */

static struct u_wv_rect
wdw_from_rect(const RECT *r)
{
	struct u_wv_rect o = {r->left, r->top, r->right, r->bottom};
	return o;
}

static bool
wdw_cloaked(HWND w)
{
	DWORD cloaked = 0;
	return SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0;
}

static bool
wdw_frame_bounds(HWND w, struct u_wv_rect *out)
{
	RECT r;
	if (FAILED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) {
		if (!GetWindowRect(w, &r)) {
			return false;
		}
	}
	*out = wdw_from_rect(&r);
	return true;
}

static const char *
wdw_process_name(struct u_weave_desktop_win32 *wdw, DWORD pid)
{
	const uint64_t now = os_monotonic_get_ns();
	if (now - wdw->pid_cache_ns > WDW_PID_CACHE_TTL_NS) {
		wdw->pid_count = 0;
		wdw->pid_cache_ns = now;
	}
	for (uint32_t i = 0; i < wdw->pid_count; i++) {
		if (wdw->pids[i].pid == pid) {
			return wdw->pids[i].name;
		}
	}
	struct wdw_pid_entry e;
	e.pid = pid;
	e.name[0] = '\0';
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (h != NULL) {
		WCHAR path[MAX_PATH];
		DWORD len = MAX_PATH;
		if (QueryFullProcessImageNameW(h, 0, path, &len)) {
			const WCHAR *base = path;
			for (const WCHAR *p = path; *p != 0; p++) {
				if (*p == L'\\' || *p == L'/') {
					base = p + 1;
				}
			}
			WideCharToMultiByte(CP_UTF8, 0, base, -1, e.name, (int)sizeof(e.name), NULL, NULL);
		}
		CloseHandle(h);
	}
	const uint32_t at = wdw->pid_count < WDW_PID_CACHE ? wdw->pid_count++ : WDW_PID_CACHE - 1;
	wdw->pids[at] = e;
	return wdw->pids[at].name;
}

/*!
 * A layered window that may let what is under it through. Per-pixel alpha
 * (UpdateLayeredWindow) cannot be asked for: the call fails, and the window
 * counts as not opaque. So does a colour key and an alpha below 255.
 */
static bool
wdw_layered_not_opaque(HWND w, LONG_PTR ex)
{
	if ((ex & WS_EX_LAYERED) == 0) {
		return false;
	}
	COLORREF key = 0;
	BYTE alpha = 255;
	DWORD flags = 0;
	if (!GetLayeredWindowAttributes(w, &key, &alpha, &flags)) {
		return true;
	}
	if ((flags & LWA_COLORKEY) != 0) {
		return true;
	}
	return (flags & LWA_ALPHA) != 0 && alpha < 255;
}

static bool
wdw_taskbar_auto_hide(struct u_weave_desktop_win32 *wdw)
{
	if (wdw->taskbar_auto_hide < 0) {
		wdw->taskbar_auto_hide = 0;
		if (wdw->appbar != NULL) {
			APPBARDATA abd;
			memset(&abd, 0, sizeof(abd));
			abd.cbSize = sizeof(abd);
			wdw->taskbar_auto_hide = (wdw->appbar(ABM_GETSTATE, &abd) & ABS_AUTOHIDE) != 0 ? 1 : 0;
		}
	}
	return wdw->taskbar_auto_hide != 0;
}

//! Does @p w hide what is under it? (Shown and not minimised is checked by the caller.)
static bool
wdw_occludes(struct u_weave_desktop_win32 *wdw, HWND w)
{
	DWORD pid = 0;
	GetWindowThreadProcessId(w, &pid);
	char cls[128];
	cls[0] = '\0';
	GetClassNameA(w, cls, (int)sizeof(cls));
	const LONG_PTR ex = GetWindowLongPtrW(w, GWL_EXSTYLE);

	struct u_wv_window_facts fa;
	memset(&fa, 0, sizeof(fa));
	fa.class_name = cls;
	fa.visible = true;
	// Never "same process": a second window of the same application covers
	// like any other. The woven window's own popups are left out by owner.
	fa.same_process = false;
	fa.cloaked = wdw_cloaked(w);
	fa.no_redirection_bitmap = (ex & WS_EX_NOREDIRECTIONBITMAP) != 0 && strcmp(cls, "ApplicationFrameWindow") == 0;
	fa.input_transparent = (ex & WS_EX_TRANSPARENT) != 0;
	fa.layered_not_opaque = wdw_layered_not_opaque(w, ex);
	if (strcmp(cls, "Shell_TrayWnd") == 0 || strcmp(cls, "Shell_SecondaryTrayWnd") == 0) {
		fa.taskbar_auto_hide = wdw_taskbar_auto_hide(wdw);
	}
	// Only open the process when nothing cheaper already decided.
	fa.process_name = "";
	if (u_wv_classify_occluder(&fa, NULL) != U_WV_OCCLUDES) {
		return false;
	}
	fa.process_name = wdw_process_name(wdw, pid);
	return u_wv_classify_occluder(&fa, NULL) == U_WV_OCCLUDES;
}

static void
wdw_read_target(struct wdw_target *t)
{
	struct u_wd_window_facts *f = &t->facts;
	memset(f, 0, sizeof(*f));
	HWND h = t->hwnd;
	f->exists = h != NULL && IsWindow(h) != FALSE;
	if (!f->exists) {
		return;
	}
	HWND root = GetAncestor(h, GA_ROOT);
	if (root == NULL) {
		root = h;
	}
	// An owned top-level window is hidden, not iconic, when its owner is minimised.
	HWND root_owner = GetAncestor(h, GA_ROOTOWNER);
	f->shown = IsWindowVisible(root) && IsWindowVisible(h);
	f->minimized = IsIconic(root) != FALSE || (root_owner != NULL && root_owner != root && IsIconic(root_owner));
	f->cloaked = wdw_cloaked(root);
	f->root = (uint64_t)(uintptr_t)root;
	RECT cr;
	POINT tl = {0, 0};
	POINT br = {0, 0};
	if (GetClientRect(h, &cr)) {
		tl.x = cr.left;
		tl.y = cr.top;
		br.x = cr.right;
		br.y = cr.bottom;
		ClientToScreen(h, &tl);
		ClientToScreen(h, &br);
	}
	f->client.left = tl.x;
	f->client.top = tl.y;
	f->client.right = br.x;
	f->client.bottom = br.y;
}

/*
 *
 * The stack.
 *
 */

/*!
 * Note top-level window @p w, met while walking the stack from the top down.
 * @return false when the walk can stop.
 */
static bool
wdw_note(struct u_weave_desktop_win32 *wdw, HWND w)
{
	bool is_root = false;
	for (uint32_t i = 0; i < wdw->target_count; i++) {
		if (wdw->targets[i].facts.exists && wdw->targets[i].facts.root == (uint64_t)(uintptr_t)w) {
			is_root = true;
		}
	}
	struct u_wd_stack_entry e;
	memset(&e, 0, sizeof(e));
	e.id = (uint64_t)(uintptr_t)w;
	if (!is_root) {
		if (!IsWindowVisible(w) || IsIconic(w)) {
			return true;
		}
		// Only what lies over a woven window matters.
		RECT wr;
		if (!GetWindowRect(w, &wr)) {
			return true;
		}
		const struct u_wv_rect wrr = wdw_from_rect(&wr);
		bool over = false;
		for (uint32_t i = 0; i < wdw->target_count && !over; i++) {
			const struct u_wv_rect x = u_wv_rect_intersect(&wrr, &wdw->targets[i].facts.client);
			over = wdw->targets[i].facts.exists && !u_wv_rect_empty(&x);
		}
		if (!over || !wdw_frame_bounds(w, &e.bounds)) {
			return true;
		}
		e.occludes = wdw_occludes(wdw, w);
		if (!e.occludes) {
			return true; // it changes nothing: not worth a slot
		}
	} else {
		// A woven window's own top-level window: it covers the ones under it
		// like any other window, and marks where its own place in the stack is.
		if (!wdw_frame_bounds(w, &e.bounds)) {
			memset(&e.bounds, 0, sizeof(e.bounds));
		}
		e.occludes = IsWindowVisible(w) && !IsIconic(w) && wdw_occludes(wdw, w);
	}
	HWND owner_root = GetAncestor(w, GA_ROOTOWNER);
	e.owner_root = (uint64_t)(uintptr_t)(owner_root != NULL ? owner_root : w);
	if (wdw->scratch_count >= U_WD_MAX_STACK) {
		wdw->scratch_overflow = true;
		return false;
	}
	wdw->scratch[wdw->scratch_count++] = e;
	// Nothing under the lowest woven window matters.
	return !(is_root && wdw->roots_left > 0 && --wdw->roots_left == 0);
}

//! One look at the desktop. @return true when something a reader sees changed.
static bool
wdw_look(struct u_weave_desktop_win32 *wdw)
{
	AcquireSRWLockShared(&wdw->lock);
	wdw->target_count = 0;
	for (uint32_t i = 0; i < U_WD_MAX_WINDOWS; i++) {
		const struct u_wd_window *w = &wdw->wd->windows[i];
		if (w->used) {
			wdw->targets[wdw->target_count].owner = w->owner;
			wdw->targets[wdw->target_count].hwnd = (HWND)(uintptr_t)w->native;
			wdw->target_count++;
		}
	}
	ReleaseSRWLockShared(&wdw->lock);
	if (wdw->target_count == 0) {
		AcquireSRWLockExclusive(&wdw->lock);
		const bool left = wdw->wd->generation != wdw->reported_generation;
		wdw->reported_generation = wdw->wd->generation;
		ReleaseSRWLockExclusive(&wdw->lock);
		return left;
	}

	// The desktop is read with no lock held: it can take a while.
	wdw->roots_left = 0;
	for (uint32_t i = 0; i < wdw->target_count; i++) {
		wdw_read_target(&wdw->targets[i]);
		if (!wdw->targets[i].facts.exists) {
			continue;
		}
		bool first = true; // two window objects may share one top-level window
		for (uint32_t k = 0; k < i; k++) {
			first = first && !(wdw->targets[k].facts.exists &&
			                   wdw->targets[k].facts.root == wdw->targets[i].facts.root);
		}
		wdw->roots_left += first ? 1 : 0;
	}
	wdw->scratch_count = 0;
	wdw->scratch_overflow = false;
	wdw->taskbar_auto_hide = -1;
	// Top of the stack down, as the per-window tracker walks it the other way.
	// A stack that changes under the walk can end it early or run it long: a
	// woven window that was not met then counts as uncovered, and a walk that
	// hits the cap makes the whole read unknown. Both keep areas 3D, and the
	// event that changed the stack brings the next look.
	uint32_t walked = 0;
	for (HWND w = GetTopWindow(NULL); w != NULL && wdw->roots_left > 0; w = GetWindow(w, GW_HWNDNEXT)) {
		if (++walked > WDW_MAX_WALK) {
			wdw->scratch_overflow = true;
			break;
		}
		if (!wdw_note(wdw, w)) {
			break;
		}
	}

	const uint64_t now_ns = os_monotonic_get_ns();
	if (wdw->movesize_active && now_ns - wdw->movesize_since_ns > U_WINDOW_VISIBILITY_MOVESIZE_TIMEOUT_NS) {
		wdw->movesize_active = false; // an end event we never saw
	}

	AcquireSRWLockExclusive(&wdw->lock);
	for (uint32_t i = 0; i < wdw->target_count; i++) {
		u_wd_window_set_facts(wdw->wd, wdw->targets[i].owner, &wdw->targets[i].facts);
	}
	wdw->stack_known = !wdw->scratch_overflow;
	wdw->stack_count = wdw->stack_known ? wdw->scratch_count : 0;
	memcpy(wdw->stack, wdw->scratch, sizeof(wdw->stack[0]) * wdw->stack_count);
	wdw->hold = wdw->movesize_active;
	(void)u_wd_step(wdw->wd, wdw->stack, wdw->stack_count, wdw->stack_known, wdw->hold, now_ns,
	                U_WINDOW_VISIBILITY_HIDE_DWELL_NS);
	// Everything since the last report, whoever made the step: this look, or a
	// setter that could not wait for it.
	const bool changed = wdw->wd->generation != wdw->reported_generation;
	wdw->reported_generation = wdw->wd->generation;
	ReleaseSRWLockExclusive(&wdw->lock);
	return changed;
}

/*
 *
 * Events.
 *
 */

static void
wdw_kick(struct u_weave_desktop_win32 *wdw, uint32_t delay_ms)
{
	const uint64_t t = os_monotonic_get_ns() + (uint64_t)delay_ms * WDW_MS_NS;
	if (wdw->kick_ns == 0 || t < wdw->kick_ns) {
		wdw->kick_ns = t;
	}
}

static void CALLBACK
wdw_win_event(HWINEVENTHOOK hook, DWORD event, HWND hwnd, LONG id_object, LONG id_child, DWORD thread, DWORD time)
{
	(void)hook;
	(void)thread;
	(void)time;
	struct u_weave_desktop_win32 *wdw = t_wdw;
	if (wdw == NULL) {
		return;
	}
	switch (event) {
	case EVENT_SYSTEM_MOVESIZESTART:
		wdw->movesize_active = true;
		wdw->movesize_since_ns = os_monotonic_get_ns();
		return;
	case EVENT_SYSTEM_MOVESIZEEND:
		wdw->movesize_active = false;
		wdw_kick(wdw, U_WINDOW_VISIBILITY_EVENT_DELAY_MS);
		return;
	case EVENT_SYSTEM_FOREGROUND:
	case EVENT_SYSTEM_MINIMIZESTART:
	case EVENT_SYSTEM_MINIMIZEEND: wdw_kick(wdw, U_WINDOW_VISIBILITY_EVENT_DELAY_MS); return;
	default: break;
	}
	// Object events: top-level windows only (the cursor and the caret raise
	// location changes too, many per second).
	if (id_object != OBJID_WINDOW || id_child != CHILDID_SELF || hwnd == NULL ||
	    GetAncestor(hwnd, GA_ROOT) != hwnd) {
		return;
	}
	wdw_kick(wdw, event == EVENT_OBJECT_LOCATIONCHANGE ? U_WINDOW_VISIBILITY_MOVE_DELAY_MS
	                                                   : U_WINDOW_VISIBILITY_EVENT_DELAY_MS);
}

//! Hooks are held only while a woven window exists: an idle service hears nothing.
static void
wdw_hooks(struct u_weave_desktop_win32 *wdw, bool want)
{
	if (want == (wdw->hook_count > 0)) {
		return;
	}
	if (!want) {
		for (uint32_t i = 0; i < wdw->hook_count; i++) {
			UnhookWinEvent(wdw->hooks[i]);
		}
		wdw->hook_count = 0;
		wdw->movesize_active = false;
		return;
	}
	static const DWORD ranges[][2] = {
	    {EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND},
	    {EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND},
	    {EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND},
	    {EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE},
	    {EVENT_OBJECT_REORDER, EVENT_OBJECT_REORDER},
	    {EVENT_OBJECT_LOCATIONCHANGE, EVENT_OBJECT_LOCATIONCHANGE},
	    {EVENT_OBJECT_CLOAKED, EVENT_OBJECT_UNCLOAKED},
	};
	for (size_t i = 0; i < sizeof(ranges) / sizeof(ranges[0]) && wdw->hook_count < WDW_MAX_HOOKS; i++) {
		HWINEVENTHOOK h =
		    SetWinEventHook(ranges[i][0], ranges[i][1], NULL, wdw_win_event, 0, 0, WINEVENT_OUTOFCONTEXT);
		if (h != NULL) {
			wdw->hooks[wdw->hook_count++] = h;
		}
	}
	U_LOG_W("ADR-067: desktop tracker: %u event hook(s) while a woven window exists", wdw->hook_count);
}

static DWORD WINAPI
wdw_thread(LPVOID ptr)
{
	struct u_weave_desktop_win32 *wdw = (struct u_weave_desktop_win32 *)ptr;
	t_wdw = wdw;

	// Every rect physical, whatever the process declared (docs/reference/dpi-awareness.md).
	wdw_dpi_context_t prev = NULL;
	wdw_set_thread_dpi_fn set_dpi = NULL;
	HMODULE user32 = GetModuleHandleW(L"user32.dll");
	if (user32 != NULL) {
		set_dpi = (wdw_set_thread_dpi_fn)(void *)GetProcAddress(user32, "SetThreadDpiAwarenessContext");
	}
	if (set_dpi != NULL) {
		prev = set_dpi(WDW_DPI_PER_MONITOR_AWARE_V2);
	}
	wdw->shell32 = LoadLibraryW(L"shell32.dll");
	if (wdw->shell32 != NULL) {
		wdw->appbar = (wdw_appbar_fn)(void *)GetProcAddress(wdw->shell32, "SHAppBarMessage");
	}

	const HANDLE handles[2] = {wdw->stop_event, wdw->wake_event};
	uint64_t next_ns = 0; // 0 = nothing due: sleep until woken
	bool quit = false;
	while (!quit) {
		uint64_t now = os_monotonic_get_ns();
		DWORD timeout = INFINITE;
		AcquireSRWLockShared(&wdw->lock);
		const uint64_t call_back_ns = wdw->call_back_ns;
		ReleaseSRWLockShared(&wdw->lock);
		uint64_t wait_ns = next_ns;
		if (call_back_ns != 0 && (wait_ns == 0 || call_back_ns < wait_ns)) {
			wait_ns = call_back_ns;
		}
		if (wait_ns != 0) {
			timeout = wait_ns > now ? (DWORD)((wait_ns - now + WDW_MS_NS - 1) / WDW_MS_NS) : 0;
		}
		const DWORD r = MsgWaitForMultipleObjectsEx(2, handles, timeout, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
		if (r == WAIT_OBJECT_0) {
			break;
		}
		bool due = r == WAIT_OBJECT_0 + 1; // a setter changed something: look now
		MSG msg;
		while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
			if (msg.message == WM_QUIT) {
				quit = true;
				break;
			}
			TranslateMessage(&msg);
			DispatchMessageW(&msg);
		}
		if (wdw->kick_ns != 0 && (next_ns == 0 || wdw->kick_ns < next_ns)) {
			next_ns = wdw->kick_ns;
		}
		now = os_monotonic_get_ns();
		const bool call_back = call_back_ns != 0 && now >= call_back_ns;
		if (quit || (!due && !call_back && (next_ns == 0 || now < next_ns))) {
			continue;
		}
		wdw->kick_ns = 0;
		if (call_back) {
			AcquireSRWLockExclusive(&wdw->lock);
			if (wdw->call_back_ns == call_back_ns) {
				wdw->call_back_ns = 0; // a later one asked meanwhile stays
			}
			ReleaseSRWLockExclusive(&wdw->lock);
		}

		AcquireSRWLockShared(&wdw->lock);
		const bool any = wdw->window_count > 0;
		ReleaseSRWLockShared(&wdw->lock);
		wdw_hooks(wdw, any);
		const bool changed = wdw_look(wdw);
		if ((changed || call_back) && wdw->on_change != NULL) {
			wdw->on_change(wdw->userdata);
		}
		if (!any) {
			next_ns = 0;
			continue;
		}
		// The safety poll, or sooner when a dwell is about to end.
		now = os_monotonic_get_ns();
		next_ns = now + (uint64_t)U_WINDOW_VISIBILITY_PERIOD_MS * WDW_MS_NS;
		AcquireSRWLockShared(&wdw->lock);
		const uint64_t dl = u_wd_deadline(wdw->wd, U_WINDOW_VISIBILITY_HIDE_DWELL_NS);
		ReleaseSRWLockShared(&wdw->lock);
		if (dl != 0 && dl < next_ns) {
			next_ns = dl > now ? dl : now + WDW_MS_NS;
		}
	}

	wdw_hooks(wdw, false);
	wdw->appbar = NULL;
	if (wdw->shell32 != NULL) {
		FreeLibrary(wdw->shell32);
	}
	t_wdw = NULL;
	if (set_dpi != NULL && prev != NULL) {
		set_dpi(prev);
	}
	return 0;
}

/*
 *
 * API.
 *
 */

struct u_weave_desktop_win32 *
u_wdw_create(uint32_t max_cells, u_wdw_change_fn on_change, void *userdata)
{
	struct u_weave_desktop_win32 *wdw = (struct u_weave_desktop_win32 *)calloc(1, sizeof(*wdw));
	if (wdw == NULL) {
		return NULL;
	}
	wdw->on_change = on_change;
	wdw->userdata = userdata;
	InitializeSRWLock(&wdw->lock);
	wdw->wd = u_wd_create(max_cells);
	wdw->stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
	wdw->wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
	if (wdw->wd != NULL && wdw->stop_event != NULL && wdw->wake_event != NULL) {
		wdw->thread = CreateThread(NULL, 0, wdw_thread, wdw, 0, NULL);
	}
	if (wdw->thread == NULL) {
		u_wdw_destroy(&wdw);
		return NULL;
	}
	return wdw;
}

void
u_wdw_destroy(struct u_weave_desktop_win32 **wdw_ptr)
{
	if (wdw_ptr == NULL || *wdw_ptr == NULL) {
		return;
	}
	struct u_weave_desktop_win32 *wdw = *wdw_ptr;
	*wdw_ptr = NULL;
	if (wdw->thread != NULL) {
		SetEvent(wdw->stop_event);
		WaitForSingleObject(wdw->thread, INFINITE);
		CloseHandle(wdw->thread);
	}
	if (wdw->stop_event != NULL) {
		CloseHandle(wdw->stop_event);
	}
	if (wdw->wake_event != NULL) {
		CloseHandle(wdw->wake_event);
	}
	u_wd_destroy(&wdw->wd);
	free(wdw);
}

//! Bring the masks up to date from what is known. Caller holds the lock, exclusive.
static bool
wdw_step_locked(struct u_weave_desktop_win32 *wdw)
{
	return u_wd_step(wdw->wd, wdw->stack, wdw->stack_count, wdw->stack_known, wdw->hold, os_monotonic_get_ns(),
	                 U_WINDOW_VISIBILITY_HIDE_DWELL_NS);
}

bool
u_wdw_set_screens(struct u_weave_desktop_win32 *wdw, const struct u_wd_screen_in *screens, uint32_t count)
{
	if (wdw == NULL) {
		return false;
	}
	AcquireSRWLockExclusive(&wdw->lock);
	const bool changed = u_wd_set_screens(wdw->wd, screens, count);
	if (changed) {
		(void)wdw_step_locked(wdw);
	}
	ReleaseSRWLockExclusive(&wdw->lock);
	if (changed) {
		SetEvent(wdw->wake_event); // the callback follows from the thread
	}
	return changed;
}

bool
u_wdw_window_add(struct u_weave_desktop_win32 *wdw, uint64_t owner, void *hwnd)
{
	if (wdw == NULL) {
		return false;
	}
	AcquireSRWLockExclusive(&wdw->lock);
	const bool ok = u_wd_window_add(wdw->wd, owner, (uint64_t)(uintptr_t)hwnd);
	uint32_t n = 0;
	for (uint32_t i = 0; i < U_WD_MAX_WINDOWS; i++) {
		n += wdw->wd->windows[i].used ? 1 : 0;
	}
	wdw->window_count = n;
	ReleaseSRWLockExclusive(&wdw->lock);
	SetEvent(wdw->wake_event);
	return ok;
}

void
u_wdw_window_remove(struct u_weave_desktop_win32 *wdw, uint64_t owner)
{
	if (wdw == NULL) {
		return;
	}
	AcquireSRWLockExclusive(&wdw->lock);
	u_wd_window_remove(wdw->wd, owner);
	uint32_t n = 0;
	for (uint32_t i = 0; i < U_WD_MAX_WINDOWS; i++) {
		n += wdw->wd->windows[i].used ? 1 : 0;
	}
	wdw->window_count = n;
	ReleaseSRWLockExclusive(&wdw->lock);
	SetEvent(wdw->wake_event); // what it covered is seen again; the last one gone drops the hooks
}

bool
u_wdw_window_declare(struct u_weave_desktop_win32 *wdw, uint64_t owner, const struct u_wd_declared *decl, bool now)
{
	if (wdw == NULL) {
		return false;
	}
	AcquireSRWLockExclusive(&wdw->lock);
	const bool changed = u_wd_window_declare(wdw->wd, owner, decl, NULL);
	if (changed && now) {
		(void)wdw_step_locked(wdw);
	}
	ReleaseSRWLockExclusive(&wdw->lock);
	if (changed && !now) {
		SetEvent(wdw->wake_event);
	}
	return changed;
}

void
u_wdw_window_at(struct u_weave_desktop_win32 *wdw, uint64_t owner, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
	if (wdw == NULL) {
		return;
	}
	const struct u_wv_rect client = {x, y, x + (int32_t)w, y + (int32_t)h};
	bool moved = false;
	AcquireSRWLockExclusive(&wdw->lock);
	for (uint32_t i = 0; i < U_WD_MAX_WINDOWS; i++) {
		struct u_wd_window *win = &wdw->wd->windows[i];
		if (win->used && win->owner == owner) {
			moved = u_wd_window_declare(wdw->wd, owner, &win->decl, &client);
			break;
		}
	}
	ReleaseSRWLockExclusive(&wdw->lock);
	if (moved) {
		SetEvent(wdw->wake_event);
	}
}

enum u_wd_verdict
u_wdw_window_verdict(struct u_weave_desktop_win32 *wdw, uint64_t owner)
{
	if (wdw == NULL) {
		return U_WD_UNKNOWN;
	}
	AcquireSRWLockShared(&wdw->lock);
	const enum u_wd_verdict v = u_wd_window_verdict(wdw->wd, owner);
	ReleaseSRWLockShared(&wdw->lock);
	return v;
}

bool
u_wdw_window_contributes(struct u_weave_desktop_win32 *wdw, uint64_t owner, uint64_t screen_id)
{
	if (wdw == NULL) {
		return false;
	}
	AcquireSRWLockShared(&wdw->lock);
	const bool c = u_wd_window_contributes(wdw->wd, owner, screen_id);
	ReleaseSRWLockShared(&wdw->lock);
	return c;
}

bool
u_wdw_screen_read(struct u_weave_desktop_win32 *wdw,
                  uint64_t screen_id,
                  uint64_t have_seq,
                  uint8_t *buf,
                  size_t cap,
                  struct u_wdw_screen_info *out)
{
	if (wdw == NULL || out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	// Exclusive: electing the writer notes who holds the role.
	AcquireSRWLockExclusive(&wdw->lock);
	struct u_wd_screen *s = u_wd_screen_find(wdw->wd, screen_id);
	const bool found = s != NULL && s->mask.mask != NULL;
	if (found) {
		out->rect = s->rect;
		out->mask_w = s->mask.mask_w;
		out->mask_h = s->mask.mask_h;
		out->div = s->mask.div;
		out->seq = s->mask.seq;
		out->any = s->mask.any;
		out->carrier = u_wd_screen_carrier(wdw->wd, screen_id);
		const size_t n = (size_t)s->mask.mask_w * s->mask.mask_h;
		if (buf != NULL && cap >= n && have_seq != s->mask.seq) {
			memcpy(buf, s->mask.mask, n);
		}
	}
	ReleaseSRWLockExclusive(&wdw->lock);
	return found;
}

void
u_wdw_call_back_at(struct u_weave_desktop_win32 *wdw, uint64_t at_ns)
{
	if (wdw == NULL || at_ns == 0) {
		return;
	}
	bool wake = false;
	AcquireSRWLockExclusive(&wdw->lock);
	if (wdw->call_back_ns == 0 || at_ns < wdw->call_back_ns) {
		wdw->call_back_ns = at_ns;
		wake = true; // the thread works its sleep out again
	}
	ReleaseSRWLockExclusive(&wdw->lock);
	if (wake) {
		SetEvent(wdw->wake_event);
	}
}
