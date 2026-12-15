// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Per-weave trace of the present-owner scan-out prediction, batched into
 *         one compact log line per @ref COMP_WEAVE_PF_TRACE_BATCH weaves.
 * @ingroup comp_util
 *
 * The 5 s summaries say how often a stated scan-out was right, not in what order
 * the right and wrong ones came. These lines hold the sequence: enough to run
 * the predictors of comp_weave_present_feedback.h again off the device, on the
 * same weaves with the same reports arriving at the same moments
 * (scripts/weave_pf_replay.sh).
 *
 * One line:
 *
 *     weave-pf-trace v1 f=<first fenceValue> t=<its weave start, ns> <row>;<row>;...
 *
 * and one row per weave, consecutive fenceValues, times in microseconds:
 *
 *     <start - t>,<landed - start>,<lag>,<median>,<grid>,<queue>[j][h]
 *
 * landed is "-" for a weave that was not reported (a swap left out, a lost or a
 * very late report). lag = how many weaves after this one had been recorded when
 * its report arrived. The last three are what each predictor stated, minus the
 * weave start, 0 = nothing. "j" = same presented frame as the row before; "h" =
 * the queue replay was held back, the value is its fallback.
 *
 * Bounded: fixed storage, one line per 32 weaves, nothing while it is off.
 */

#pragma once

#include "util/comp_weave_present_feedback.h"

#include <inttypes.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Weaves per line.
#define COMP_WEAVE_PF_TRACE_BATCH 32
//! A row is written this many weaves after its batch ended, so its report can arrive.
#define COMP_WEAVE_PF_TRACE_WAIT 16
#define COMP_WEAVE_PF_TRACE_ROWS 64
//! Holds any line (32 rows of at most 60 characters and the head).
#define COMP_WEAVE_PF_TRACE_LINE 2048
#define COMP_WEAVE_PF_TRACE_TAG "weave-pf-trace v1"

struct comp_weave_pf_trace_row
{
	uint64_t fence_value;
	uint64_t start_ns;
	uint64_t landed_ns; //!< 0 = not reported
	uint64_t lag;
	uint64_t stated_ns[COMP_WEAVE_PF_PREDICTORS]; //!< absolute, 0 = none
	bool joins_previous;
	bool held_back;
};

struct comp_weave_pf_trace
{
	struct comp_weave_pf_trace_row rows[COMP_WEAVE_PF_TRACE_ROWS]; //!< slot = fence_value % ROWS
	uint64_t first;                                                //!< first fenceValue not written yet, 0 = idle
	uint64_t last;                                                 //!< newest fenceValue recorded
};

//! Forget everything (the trace was switched off, or a new session).
static inline void
comp_weave_pf_trace_reset(struct comp_weave_pf_trace *t)
{
	memset(t, 0, sizeof(*t));
}

//! One weave, with the arguments of @ref comp_weave_pf_record_weave.
static inline void
comp_weave_pf_trace_weave(struct comp_weave_pf_trace *t,
                          uint64_t fence_value,
                          uint64_t weave_start_ns,
                          const struct comp_weave_pf_statement *all,
                          bool joins_previous)
{
	if (t->first == 0 || fence_value != t->last + 1) {
		comp_weave_pf_trace_reset(t); // rows must be consecutive
		t->first = fence_value;
	}
	t->last = fence_value;
	struct comp_weave_pf_trace_row *row = &t->rows[fence_value % COMP_WEAVE_PF_TRACE_ROWS];
	memset(row, 0, sizeof(*row));
	row->fence_value = fence_value;
	row->start_ns = weave_start_ns;
	row->joins_previous = joins_previous;
	row->held_back = all->queue_raw_ns != 0 && !all->queue_used;
	memcpy(row->stated_ns, all->scanout_ns, sizeof(row->stated_ns));
}

//! One accepted report.
static inline void
comp_weave_pf_trace_report(struct comp_weave_pf_trace *t, uint64_t fence_value, uint64_t landed_ns)
{
	struct comp_weave_pf_trace_row *row = &t->rows[fence_value % COMP_WEAVE_PF_TRACE_ROWS];
	if (t->first == 0 || row->fence_value != fence_value) {
		return;
	}
	row->landed_ns = landed_ns;
	row->lag = t->last - fence_value;
}

/*!
 * Write the next batch into @p out when it is complete. Call after every weave.
 *
 * @return true when @p out holds a line.
 */
static inline bool
comp_weave_pf_trace_take_line(struct comp_weave_pf_trace *t, char out[COMP_WEAVE_PF_TRACE_LINE])
{
	if (t->first == 0 || t->last + 1 < t->first + COMP_WEAVE_PF_TRACE_BATCH + COMP_WEAVE_PF_TRACE_WAIT) {
		return false;
	}
	const uint64_t base = t->rows[t->first % COMP_WEAVE_PF_TRACE_ROWS].start_ns;
	int n = snprintf(out, COMP_WEAVE_PF_TRACE_LINE, COMP_WEAVE_PF_TRACE_TAG " f=%" PRIu64 " t=%" PRIu64 " ",
	                 t->first, base);
	for (uint32_t i = 0; i < COMP_WEAVE_PF_TRACE_BATCH && n > 0 && n < COMP_WEAVE_PF_TRACE_LINE; i++) {
		const struct comp_weave_pf_trace_row *r = &t->rows[(t->first + i) % COMP_WEAVE_PF_TRACE_ROWS];
		uint64_t stated_us[COMP_WEAVE_PF_PREDICTORS];
		for (uint32_t k = 0; k < COMP_WEAVE_PF_PREDICTORS; k++) {
			stated_us[k] = r->stated_ns[k] != 0 ? (r->stated_ns[k] - r->start_ns) / 1000 : 0;
		}
		char landed[24] = "-";
		if (r->landed_ns != 0) {
			snprintf(landed, sizeof(landed), "%" PRIu64, (r->landed_ns - r->start_ns) / 1000);
		}
		n += snprintf(out + n, (size_t)(COMP_WEAVE_PF_TRACE_LINE - n),
		              "%" PRIu64 ",%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 "%s%s;",
		              (r->start_ns - base) / 1000, landed, r->lag, stated_us[COMP_WEAVE_PF_MEDIAN_ONLY],
		              stated_us[COMP_WEAVE_PF_GRID], stated_us[COMP_WEAVE_PF_QUEUE],
		              r->joins_previous ? "j" : "", r->held_back ? "h" : "");
	}
	t->first += COMP_WEAVE_PF_TRACE_BATCH;
	return n > 0 && n < COMP_WEAVE_PF_TRACE_LINE;
}

#ifdef __cplusplus
}
#endif
