// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The runtime's WS_CHILD present window: for an app window that already
 *         has a DXGI swapchain of its own, and for an opaque chain that a
 *         composed one may replace.
 *
 * DXGI allows one flip-model swapchain per HWND. When the app's window already
 * carries one (an app or injector that renders into its own window and also
 * binds it through XR_DXR_win32_window_binding), CreateSwapChainForHwnd on it
 * fails with E_ACCESSDENIED. The targets then present into a WS_CHILD window of
 * the app's window instead, placed at (0,0) of its client area and sized to it,
 * so the child's client origin and size ARE the app window's client origin and
 * size: anything that anchors on the app's window (the display processor's
 * position/phase anchor, canvas metrics) stays correct without knowing.
 *
 * The child lives on its own thread with its own message loop. Otherwise DXGI
 * Present() deadlocks when the parent enters a modal move/size loop: the
 * parent's UI thread is blocked and Present() sends a message to the window.
 *
 * The second use is the lazy present chain's opaque chain (#3129), in a
 * present-only child (@ref comp_child_window_win_create_present_only). Once an
 * HWND flip chain on the app's own window is released, DWM keeps showing its
 * last frame on that window, under every transparent pixel of the
 * DirectComposition chain that replaced it, for as long as the window lives. A
 * chain on a child goes away with the child.
 *
 * Shared by the D3D11 target (the hub and the native D3D11 leg) and the D3D12
 * own-legs target. Nothing here moves, resizes, restyles or reorders the app's
 * window, and the child is never topmost.
 *
 * @ingroup comp_util
 */

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct comp_child_window_win;

/*!
 * Create the child window of @p parent_hwnd (an HWND) on a dedicated thread,
 * at (0,0) and @p width x @p height. Pumps sent messages while it waits (the
 * creation can send to the parent's thread), bounded at 5 s.
 *
 * @return The child, or NULL on failure (logged).
 */
struct comp_child_window_win *
comp_child_window_win_create(void *parent_hwnd, uint32_t width, uint32_t height);

/*!
 * Start creating a present-only child of @p parent_hwnd and return at once: ask
 * @ref comp_child_window_win_poll when it is ready. For a caller that holds the
 * compositor lock and may not wait on any window thread.
 *
 * It differs from @ref comp_child_window_win_create in this: it has no
 * redirection bitmap (it shows nothing until its swapchain presents), it is
 * disabled (mouse input reaches the app's window, and it never takes focus), it
 * sits under any child window the app has, it has the parent's DPI awareness,
 * it covers the parent's client area as read on its own thread (@p width x
 * @p height only while that is empty), and neither
 * @ref comp_child_window_win_resize nor @ref comp_child_window_win_destroy
 * waits for its thread.
 *
 * @return The child, or NULL when its thread could not be started (logged).
 */
struct comp_child_window_win *
comp_child_window_win_create_present_only(void *parent_hwnd, uint32_t width, uint32_t height);

enum comp_child_window_win_state
{
	COMP_CHILD_WINDOW_WIN_PENDING = 0,
	COMP_CHILD_WINDOW_WIN_READY,
	//! Not created, or not within 5 s. Destroy it.
	COMP_CHILD_WINDOW_WIN_FAILED,
};

//! Is the child's window there yet? Never waits. NULL = FAILED.
enum comp_child_window_win_state
comp_child_window_win_poll(const struct comp_child_window_win *child);

//! The child's HWND (NULL only while a present-only child is not READY).
void *
comp_child_window_win_hwnd(const struct comp_child_window_win *child);

//! Resize the child to @p width x @p height at (0,0); a present-only child
//! follows its parent's client area instead, shortly after. NULL child = no-op.
void
comp_child_window_win_resize(struct comp_child_window_win *child, uint32_t width, uint32_t height);

/*!
 * Close the child and join its thread (bounded at 5 s; a present-only child's
 * thread is not joined, it logs one WARN with @p reason when the window is
 * gone). Release every swapchain bound to the child first. NULL / *NULL =
 * no-op; sets *@p child_ptr to NULL.
 *
 * @param reason Why, for the log. Static storage.
 */
void
comp_child_window_win_destroy(struct comp_child_window_win **child_ptr, const char *reason);

#ifdef __cplusplus
}
#endif
