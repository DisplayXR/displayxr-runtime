// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  When did the GPU reach a fence value? Timed by the thread pool, nobody waits.
 * @ingroup comp_util
 *
 * For any fence with `GetCompletedValue` / `SetEventOnCompletion` (ID3D11Fence,
 * ID3D12Fence). One owner thread at a time arms and reads (the compositor lock);
 * the thread pool only stores a time. All zeros is a valid initial state.
 */

#pragma once

#include "os/os_time.h"

#include <windows.h>
#include <stdint.h>

#define COMP_FENCE_STAMP_SLOTS 4

struct comp_fence_stamp_slot
{
	PTP_WAIT wait;
	HANDLE event;
	uint64_t key; //!< 0 = never armed
	volatile LONG64 done_ns;
};

struct comp_fence_stamp
{
	struct comp_fence_stamp_slot slots[COMP_FENCE_STAMP_SLOTS];
};

static inline void CALLBACK
comp_fence_stamp_cb(PTP_CALLBACK_INSTANCE inst, PVOID ctx, PTP_WAIT wait, TP_WAIT_RESULT res)
{
	(void)inst;
	(void)wait;
	(void)res;
	InterlockedExchange64(&static_cast<struct comp_fence_stamp_slot *>(ctx)->done_ns,
	                      (LONG64)os_monotonic_get_ns());
}

//! Time when @p fence reaches @p value, under the name @p key (not 0). Dropped when every slot is still pending.
template <typename Fence>
static inline void
comp_fence_stamp_arm(struct comp_fence_stamp *fs, Fence *fence, uint64_t value, uint64_t key)
{
	struct comp_fence_stamp_slot *e = nullptr;
	for (auto &c : fs->slots) {
		const bool pending = c.key != 0 && InterlockedCompareExchange64(&c.done_ns, 0, 0) == 0;
		if (!pending && (e == nullptr || c.key < e->key)) {
			e = &c;
		}
	}
	if (e == nullptr) {
		return;
	}
	if (e->event == nullptr) {
		e->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	}
	if (e->event != nullptr && e->wait == nullptr) {
		e->wait = CreateThreadpoolWait(comp_fence_stamp_cb, e, nullptr);
	}
	if (e->wait == nullptr) {
		return;
	}
	e->key = key;
	InterlockedExchange64(&e->done_ns, 0);
	SetThreadpoolWait(e->wait, e->event, nullptr);
	if (FAILED(fence->SetEventOnCompletion(value, e->event))) {
		SetThreadpoolWait(e->wait, nullptr, nullptr);
		e->key = 0;
	}
}

//! The time for @p key, 0 = not reached yet (or not timed).
static inline uint64_t
comp_fence_stamp_get(struct comp_fence_stamp *fs, uint64_t key)
{
	for (auto &e : fs->slots) {
		if (key != 0 && e.key == key) {
			return (uint64_t)InterlockedCompareExchange64(&e.done_ns, 0, 0);
		}
	}
	return 0;
}

/*!
 * Stop for good: no callback runs or can start after this. An event the fence
 * has yet to signal is leaked, never closed under it.
 */
static inline void
comp_fence_stamp_stop(struct comp_fence_stamp *fs)
{
	for (auto &e : fs->slots) {
		if (e.wait != nullptr) {
			SetThreadpoolWait(e.wait, nullptr, nullptr);
			WaitForThreadpoolWaitCallbacks(e.wait, TRUE);
			CloseThreadpoolWait(e.wait);
		}
		if (e.event != nullptr) {
			const bool signalled =
			    e.key == 0 || e.done_ns != 0 || WaitForSingleObject(e.event, 5) == WAIT_OBJECT_0;
			if (signalled) {
				CloseHandle(e.event);
			}
		}
		e = {};
	}
}
