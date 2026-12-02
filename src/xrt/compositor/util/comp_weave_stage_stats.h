// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Per-weave stage timing for a present-owner weave route: a fixed-size,
 *         allocation-free window of samples with p50 / p95 / max per stage, a
 *         5 s throttle, the per-weave IPC call count, and the thread-priority
 *         ladder the route's handler thread climbs.
 * @ingroup comp_util
 *
 * The Android weave engine (comp_multi_weave_android.c) runs the whole weave on
 * the client's IPC thread, inside the synchronous submit. When a heavy app
 * (a video call) loads every core, the caller's synchronous submit grows from
 * ~3-4 ms to ~11-12 ms while the runtime's own work stays under 1 ms, so the
 * question is WHERE the handler's time goes: waiting the previous weave's GPU
 * work, importing buffers and fences, recording, the display processor's
 * weave, the submit and its completion, or simply not being scheduled between
 * two calls. This header is the bookkeeping for that line; it holds no Vulkan
 * or Android types so it is tested on the host.
 *
 * Samples are nanoseconds saturated to 32 bits (4.29 s), stored per stage up to
 * @ref COMP_WEAVE_STAGE_CAP per window (5 s at 60 weaves/s is 300); past that
 * a sample is counted as dropped, never stored. Percentiles are nearest-rank
 * over the stored samples, computed into caller scratch at report time only.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Samples kept per stage per window (5 s at up to ~100 weaves/s).
#define COMP_WEAVE_STAGE_CAP 512

/*!
 * The stages of one weave, in handler order. GAP is the time between the
 * previous weave's return and this one's entry (the caller's own frame plus
 * the other IPC calls plus any time this thread was runnable and not running).
 */
enum comp_weave_stage
{
	COMP_WEAVE_STAGE_GAP = 0,  //!< previous return -> this entry
	COMP_WEAVE_STAGE_GPU_WAIT, //!< CPU wait for the previous weave's GPU work on this ring slot
	COMP_WEAVE_STAGE_IMPORT,   //!< buffer import + acquire-fence poll/import
	COMP_WEAVE_STAGE_RECORD,   //!< command recording (incl. the pre-weave batch submit under the split)
	COMP_WEAVE_STAGE_DP,       //!< the display processor's process_atlas (its weave)
	COMP_WEAVE_STAGE_SUBMIT,   //!< final vkQueueSubmit + synchronous completion wait (if any)
	COMP_WEAVE_STAGE_TOTAL,    //!< entry -> return of the whole weave
	COMP_WEAVE_STAGE_COUNT,
};

//! The IPC calls a present-owner makes per weave.
enum comp_weave_ipc
{
	COMP_WEAVE_IPC_PRESENT_FEEDBACK = 0,
	COMP_WEAVE_IPC_ACQUIRE_FENCE,
	COMP_WEAVE_IPC_SUBMIT,
	COMP_WEAVE_IPC_COUNT,
};

struct comp_weave_stage_stats
{
	uint32_t samples[COMP_WEAVE_STAGE_COUNT][COMP_WEAVE_STAGE_CAP];
	uint32_t n[COMP_WEAVE_STAGE_COUNT];
	uint32_t dropped;                   //!< samples not stored (window full)
	uint32_t weaves;                    //!< weaves that completed in this window
	uint32_t refused;                   //!< submits that did not weave
	uint32_t ipc[COMP_WEAVE_IPC_COUNT]; //!< IPC calls of each kind in this window
	uint64_t window_start_ns;           //!< 0 = no window open
};

struct comp_weave_stage_pct
{
	uint32_t n;
	uint64_t p50_ns, p95_ns, max_ns;
};

struct comp_weave_stage_summary
{
	struct comp_weave_stage_pct stage[COMP_WEAVE_STAGE_COUNT];
	uint32_t weaves, refused, dropped;
	uint32_t ipc[COMP_WEAVE_IPC_COUNT];
	double ipc_per_weave; //!< all IPC calls / weaves (0 with no weave)
	uint64_t window_ns;
};

static inline uint32_t
comp_weave_stage_saturate(uint64_t ns)
{
	return ns > UINT32_MAX ? UINT32_MAX : (uint32_t)ns;
}

//! Open the window at @p now_ns if none is open.
static inline void
comp_weave_stage_open(struct comp_weave_stage_stats *st, uint64_t now_ns)
{
	if (st->window_start_ns == 0) {
		st->window_start_ns = now_ns != 0 ? now_ns : 1;
	}
}

static inline void
comp_weave_stage_add(struct comp_weave_stage_stats *st, enum comp_weave_stage stage, uint64_t ns)
{
	if ((unsigned)stage >= COMP_WEAVE_STAGE_COUNT) {
		return;
	}
	if (st->n[stage] >= COMP_WEAVE_STAGE_CAP) {
		st->dropped++;
		return;
	}
	st->samples[stage][st->n[stage]++] = comp_weave_stage_saturate(ns);
}

static inline void
comp_weave_stage_note_ipc(struct comp_weave_stage_stats *st, enum comp_weave_ipc kind)
{
	if ((unsigned)kind < COMP_WEAVE_IPC_COUNT) {
		st->ipc[kind]++;
	}
}

/*!
 * True when the window opened at least @p period_ns before @p now_ns, i.e. a
 * report is due. A window that is not open is never due.
 */
static inline bool
comp_weave_stage_due(const struct comp_weave_stage_stats *st, uint64_t now_ns, uint64_t period_ns)
{
	return st->window_start_ns != 0 && now_ns >= st->window_start_ns && now_ns - st->window_start_ns >= period_ns;
}

static inline int
comp_weave_stage_cmp_u32(const void *a, const void *b)
{
	const uint32_t x = *(const uint32_t *)a;
	const uint32_t y = *(const uint32_t *)b;
	return x < y ? -1 : (x > y ? 1 : 0);
}

/*!
 * Nearest-rank percentile @p pct (0-100] of @p sorted[0..n). n = 0 gives 0.
 */
static inline uint32_t
comp_weave_stage_nearest_rank(const uint32_t *sorted, uint32_t n, uint32_t pct)
{
	if (n == 0) {
		return 0;
	}
	// rank = ceil(pct/100 * n), 1-based.
	uint64_t rank = ((uint64_t)pct * n + 99) / 100;
	if (rank < 1) {
		rank = 1;
	}
	if (rank > n) {
		rank = n;
	}
	return sorted[rank - 1];
}

/*!
 * Summarise the window ending at @p now_ns into @p out and start a fresh one
 * at @p now_ns. Sorts the stored samples in place (they are discarded anyway),
 * so it allocates nothing.
 */
static inline void
comp_weave_stage_take(struct comp_weave_stage_stats *st, uint64_t now_ns, struct comp_weave_stage_summary *out)
{
	memset(out, 0, sizeof(*out));
	for (uint32_t s = 0; s < COMP_WEAVE_STAGE_COUNT; s++) {
		const uint32_t n = st->n[s];
		out->stage[s].n = n;
		if (n == 0) {
			continue;
		}
		qsort(st->samples[s], n, sizeof(uint32_t), comp_weave_stage_cmp_u32);
		out->stage[s].p50_ns = comp_weave_stage_nearest_rank(st->samples[s], n, 50);
		out->stage[s].p95_ns = comp_weave_stage_nearest_rank(st->samples[s], n, 95);
		out->stage[s].max_ns = st->samples[s][n - 1];
	}
	out->weaves = st->weaves;
	out->refused = st->refused;
	out->dropped = st->dropped;
	uint32_t calls = 0;
	for (uint32_t k = 0; k < COMP_WEAVE_IPC_COUNT; k++) {
		out->ipc[k] = st->ipc[k];
		calls += st->ipc[k];
	}
	out->ipc_per_weave = st->weaves != 0 ? (double)calls / (double)st->weaves : 0.0;
	out->window_ns = (st->window_start_ns != 0 && now_ns > st->window_start_ns) ? now_ns - st->window_start_ns : 0;

	// Fresh window. The sample arrays need no clearing: n bounds every read.
	memset(st->n, 0, sizeof(st->n));
	memset(st->ipc, 0, sizeof(st->ipc));
	st->dropped = 0;
	st->weaves = 0;
	st->refused = 0;
	st->window_start_ns = now_ns != 0 ? now_ns : 1;
}

/*
 *
 * Thread priority ladder.
 *
 */

/*!
 * The nice values the weave handler thread tries, best first. -8 is Android's
 * THREAD_PRIORITY_URGENT_DISPLAY, what a browser's draw / compositor threads
 * run at; each later rung is tried only when the previous one is refused.
 */
static const int comp_weave_nice_ladder[] = {-8, -6, -4, -2, -1};

//! Tries to set nice @p value on the calling thread; true when it took effect.
typedef bool (*comp_weave_try_nice_fn)(int value, void *user);

/*!
 * Climb @ref comp_weave_nice_ladder: the first rung @p try_nice accepts wins.
 * A rung at or above @p current (no better than what the thread has) is never
 * tried, and if every rung is refused the thread keeps @p current.
 *
 * @return the nice value the thread ends up with.
 */
static inline int
comp_weave_apply_nice_ladder(int current, comp_weave_try_nice_fn try_nice, void *user)
{
	for (size_t i = 0; i < sizeof(comp_weave_nice_ladder) / sizeof(comp_weave_nice_ladder[0]); i++) {
		const int v = comp_weave_nice_ladder[i];
		if (v >= current) {
			break; // already at least this good
		}
		if (try_nice(v, user)) {
			return v;
		}
	}
	return current;
}

#ifdef __cplusplus
}
#endif
