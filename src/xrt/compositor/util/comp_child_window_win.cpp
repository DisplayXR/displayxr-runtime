// Copyright 2025-2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The runtime's WS_CHILD present window (see comp_child_window_win.h).
 *
 * Moved here from the D3D12 target's E_ACCESSDENIED fallback so the D3D11
 * target can share it. The present-only variant (#3129) shares the thread and
 * its message loop, and never makes the caller wait.
 *
 * @ingroup comp_util
 */

#include "comp_child_window_win.h"

#include "util/u_logging.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>

/*!
 * Shared by the owner and the window's thread, one reference each: neither has
 * to wait for the other before it lets go.
 */
struct comp_child_window_win
{
	std::atomic<int> refs;
	HWND parent_hwnd;
	uint32_t width;
	uint32_t height;
	//! Present-only (#3129): see @ref comp_child_window_win_create_present_only.
	bool present_only;
	//! The window, once it exists (written by its thread, before ready_event).
	std::atomic<HWND> child_hwnd;
	//! The owner let go: the thread destroys the window, also one it had not
	//! finished creating.
	std::atomic<bool> closing;
	//! Why, for the log. Static storage; written before @ref closing.
	const char *close_reason;
	HANDLE ready_event;
	HANDLE thread_handle;
	ULONGLONG start_ms;
};

static const wchar_t *CHILD_WINDOW_CLASS = L"DisplayXRChildPresentWindow";

//! Bound on the creation of the window; past it the child counts as failed.
#define CHILD_WINDOW_CREATE_TIMEOUT_MS 5000

//! Present-only: follow the parent's client area, on the window's own thread
//! (wParam/lParam: the size to use when the parent has no client area).
#define WM_DXR_CHILD_COVER (WM_APP + 1)

static void
child_unref(struct comp_child_window_win *ctx)
{
	if (ctx->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
		CloseHandle(ctx->ready_event);
		delete ctx;
	}
}

//! The module this code is in. The window class belongs to it, not to the
//! host's exe: a class outlives the DLL that registered it, so one keyed to the
//! exe would keep pointing at the window procedure of an unloaded runtime.
static HMODULE
own_module(DWORD flags)
{
	HMODULE m = nullptr;
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | flags, (LPCWSTR)&CHILD_WINDOW_CLASS, &m);
	return m;
}

/*!
 * The parent's client size, in the calling thread's coordinate space; the
 * fallback while it is empty (a minimized window), so a child made or resized
 * then still covers the window once it is restored.
 */
static void
child_cover_size(HWND parent, uint32_t fallback_w, uint32_t fallback_h, int *out_w, int *out_h)
{
	RECT rc = {};
	if (GetClientRect(parent, &rc) && rc.right > 0 && rc.bottom > 0) {
		*out_w = rc.right;
		*out_h = rc.bottom;
	} else {
		*out_w = (int)fallback_w;
		*out_h = (int)fallback_h;
	}
}

static LRESULT CALLBACK
child_wnd_proc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam)
{
	switch (message) {
	case WM_DESTROY: PostQuitMessage(0); return 0;
	case WM_DXR_CHILD_COVER: {
		int w = 0, h = 0;
		child_cover_size(GetParent(hWnd), (uint32_t)wParam, (uint32_t)lParam, &w, &h);
		SetWindowPos(hWnd, nullptr, 0, 0, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
		return 0;
	}
	default: return DefWindowProcW(hWnd, message, wParam, lParam);
	}
}

static bool
ensure_child_window_class_registered(HMODULE module)
{
	WNDCLASSEXW wc = {};
	wc.cbSize = sizeof(wc);
	wc.lpfnWndProc = child_wnd_proc;
	wc.hInstance = module;
	wc.lpszClassName = CHILD_WINDOW_CLASS;
	return RegisterClassExW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
}

static HWND
child_window_create_on_thread(struct comp_child_window_win *ctx)
{
	const HMODULE module = own_module(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT);
	ensure_child_window_class_registered(module);

	// NOPARENTNOTIFY: neither creation nor destruction sends to the parent's
	// thread, which may be blocked in a call into the runtime.
	DWORD ex_style = WS_EX_NOPARENTNOTIFY;
	DWORD style = WS_CHILD | WS_VISIBLE;
	int w = (int)ctx->width, h = (int)ctx->height;
	if (ctx->present_only) {
		// A child must have its parent's DPI awareness, whatever the process
		// default is; it also makes the client rect below the parent's own.
		SetThreadDpiAwarenessContext(GetWindowDpiAwarenessContext(ctx->parent_hwnd));
		child_cover_size(ctx->parent_hwnd, ctx->width, ctx->height, &w, &h);
		// No surface of its own: only its swapchain ever shows. Disabled: hit
		// testing skips it, so mouse input goes to the app's window as if the
		// child were not there (HTTRANSPARENT would not do: it only passes
		// messages on within one thread), and it can never take the focus.
		ex_style |= WS_EX_NOREDIRECTIONBITMAP;
		style |= WS_DISABLED;
	}
	HWND hwnd =
	    CreateWindowExW(ex_style, CHILD_WINDOW_CLASS, L"", style, 0, 0, w, h, ctx->parent_hwnd, NULL, module, NULL);
	if (hwnd != nullptr && ctx->present_only) {
		// Under any child window the app has, where a chain on the app's
		// window itself would show.
		SetWindowPos(hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
	}
	return hwnd;
}

static DWORD
child_window_thread_run(struct comp_child_window_win *ctx)
{
	HWND hwnd = child_window_create_on_thread(ctx);
	const DWORD err = hwnd == nullptr ? GetLastError() : 0;
	ctx->child_hwnd.store(hwnd);
	SetEvent(ctx->ready_event);

	if (hwnd == nullptr) {
		U_LOG_E("Child window thread: CreateWindowExW failed: %lu", err);
		return 1;
	}

	U_LOG_I("Child window thread: HWND=%p (parent=%p), running message loop", (void *)hwnd,
	        (void *)ctx->parent_hwnd);

	// Closed before the window existed: the owner had nothing to post to. (It
	// sets closing, then reads child_hwnd; this is the other order, so one of
	// the two always sees the other.)
	if (ctx->closing.load()) {
		DestroyWindow(hwnd);
	}

	MSG msg;
	while (GetMessageW(&msg, NULL, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}

	if (ctx->present_only) {
		U_LOG_W("child present window %p destroyed (%s)", (void *)hwnd,
		        ctx->closing.load() ? ctx->close_reason : "its parent window was destroyed");
	} else {
		U_LOG_I("Child window thread: exiting");
	}
	return 0;
}

static DWORD WINAPI
child_window_thread_func(LPVOID param)
{
	struct comp_child_window_win *ctx = (struct comp_child_window_win *)param;
	const DWORD ret = child_window_thread_run(ctx);
	child_unref(ctx);
	// The reference child_window_start took for this thread: nobody has to
	// join it before the runtime DLL is unloaded.
	FreeLibraryAndExitThread(own_module(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT), ret);
}

static struct comp_child_window_win *
child_window_start(void *parent_hwnd, uint32_t width, uint32_t height, bool present_only)
{
	auto *ctx = new comp_child_window_win();
	ctx->refs.store(2);
	ctx->parent_hwnd = static_cast<HWND>(parent_hwnd);
	ctx->width = width;
	ctx->height = height;
	ctx->present_only = present_only;
	ctx->close_reason = "";
	ctx->start_ms = GetTickCount64();

	ctx->ready_event = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (ctx->ready_event == NULL) {
		U_LOG_E("Failed to create child window ready event");
		delete ctx;
		return nullptr;
	}

	HMODULE pinned = own_module(0);
	ctx->thread_handle = CreateThread(NULL, 0, child_window_thread_func, ctx, 0, NULL);
	if (ctx->thread_handle == NULL) {
		U_LOG_E("Failed to create child window thread");
		FreeLibrary(pinned);
		CloseHandle(ctx->ready_event);
		delete ctx;
		return nullptr;
	}
	return ctx;
}

//! Tell the window's thread to destroy it. Never waits.
static void
child_window_request_close(struct comp_child_window_win *ctx, const char *reason)
{
	ctx->close_reason = reason;
	ctx->closing.store(true);
	HWND hwnd = ctx->child_hwnd.load();
	if (hwnd != nullptr) {
		PostMessageW(hwnd, WM_CLOSE, 0, 0);
	}
}

//! Drop the owner's side.
static void
child_window_release(struct comp_child_window_win *ctx)
{
	CloseHandle(ctx->thread_handle);
	child_unref(ctx);
}

extern "C" struct comp_child_window_win *
comp_child_window_win_create(void *parent_hwnd, uint32_t width, uint32_t height)
{
	struct comp_child_window_win *ctx = child_window_start(parent_hwnd, width, height, /*present_only=*/false);
	if (ctx == nullptr) {
		return nullptr;
	}

	// Wait for the child window thread, but pump sent messages.
	// CreateWindowExW(WS_CHILD) on the child thread can send to the parent's
	// thread (this thread) via SendMessage. If we block with
	// WaitForSingleObject, that SendMessage deadlocks.
	// MsgWaitForMultipleObjects + QS_SENDMESSAGE lets us process it.
	DWORD wait;
	DWORD deadline = GetTickCount() + CHILD_WINDOW_CREATE_TIMEOUT_MS;
	for (;;) {
		DWORD remaining = deadline - GetTickCount();
		if ((int)remaining <= 0) {
			wait = WAIT_TIMEOUT;
			break;
		}
		wait = MsgWaitForMultipleObjects(1, &ctx->ready_event, FALSE, remaining, QS_SENDMESSAGE);
		if (wait == WAIT_OBJECT_0) {
			break; // Event signaled: child window created
		}
		if (wait == WAIT_OBJECT_0 + 1) {
			// Sent message pending: dispatch it and loop
			MSG msg;
			while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE | PM_QS_SENDMESSAGE)) {
				TranslateMessage(&msg);
				DispatchMessageW(&msg);
			}
			continue;
		}
		// Timeout or error
		break;
	}

	if (wait != WAIT_OBJECT_0 || ctx->child_hwnd.load() == nullptr) {
		U_LOG_E("Child window thread failed to create HWND");
		child_window_request_close(ctx, "creation failed");
		WaitForSingleObject(ctx->thread_handle, 1000);
		child_window_release(ctx);
		return nullptr;
	}

	return ctx;
}

extern "C" struct comp_child_window_win *
comp_child_window_win_create_present_only(void *parent_hwnd, uint32_t width, uint32_t height)
{
	return child_window_start(parent_hwnd, width, height, /*present_only=*/true);
}

extern "C" enum comp_child_window_win_state
comp_child_window_win_poll(const struct comp_child_window_win *child)
{
	if (child == nullptr) {
		return COMP_CHILD_WINDOW_WIN_FAILED;
	}
	if (WaitForSingleObject(child->ready_event, 0) == WAIT_OBJECT_0) {
		return child->child_hwnd.load() != nullptr ? COMP_CHILD_WINDOW_WIN_READY : COMP_CHILD_WINDOW_WIN_FAILED;
	}
	return GetTickCount64() - child->start_ms > CHILD_WINDOW_CREATE_TIMEOUT_MS ? COMP_CHILD_WINDOW_WIN_FAILED
	                                                                           : COMP_CHILD_WINDOW_WIN_PENDING;
}

extern "C" void *
comp_child_window_win_hwnd(const struct comp_child_window_win *child)
{
	return child != nullptr ? (void *)child->child_hwnd.load() : nullptr;
}

extern "C" void
comp_child_window_win_resize(struct comp_child_window_win *child, uint32_t width, uint32_t height)
{
	HWND hwnd = child != nullptr ? child->child_hwnd.load() : nullptr;
	if (hwnd == nullptr) {
		return;
	}
	if (child->present_only) {
		PostMessageW(hwnd, WM_DXR_CHILD_COVER, (WPARAM)width, (LPARAM)height);
		return;
	}
	MoveWindow(hwnd, 0, 0, (int)width, (int)height, TRUE);
}

extern "C" void
comp_child_window_win_destroy(struct comp_child_window_win **child_ptr, const char *reason)
{
	if (child_ptr == nullptr || *child_ptr == nullptr)
		return;

	struct comp_child_window_win *ctx = *child_ptr;
	*child_ptr = nullptr;

	child_window_request_close(ctx, reason);
	if (!ctx->present_only) {
		WaitForSingleObject(ctx->thread_handle, 5000);
	}
	child_window_release(ctx);
}
