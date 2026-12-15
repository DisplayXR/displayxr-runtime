// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Reads comp_weave_pf_trace.h lines back and runs the predictors again
 *         on the same weaves, with the same reports arriving at the same moments.
 *
 * Used by tests_comp_weave_present_feedback.cpp and by the command line tool
 * weave_pf_replay.cpp (scripts/weave_pf_replay.sh).
 */

#pragma once

#include "util/comp_weave_pf_trace.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace weave_pf_replay {

struct Row
{
	uint64_t fence = 0;
	uint64_t start_ns = 0;
	uint64_t landed_ns = 0; // 0 = not reported
	uint64_t lag = 0;
	uint64_t stated_ns[COMP_WEAVE_PF_PREDICTORS] = {}; // absolute, 0 = none
	bool joins = false;
	bool held_back = false;
};

//! Append the rows of @p line (a whole log line; anything before the tag is skipped).
inline bool
parse_line(const std::string &line, std::vector<Row> &out)
{
	const size_t at = line.find(COMP_WEAVE_PF_TRACE_TAG);
	if (at == std::string::npos) {
		return false;
	}
	const char *c = line.c_str() + at + strlen(COMP_WEAVE_PF_TRACE_TAG);
	unsigned long long fence = 0, base = 0;
	int used = 0;
	if (sscanf(c, " f=%llu t=%llu %n", &fence, &base, &used) != 2 || used == 0) {
		return false;
	}
	c += used;
	std::vector<Row> rows;
	while (*c >= '0' && *c <= '9') {
		char *e = nullptr;
		Row r;
		r.fence = fence + rows.size();
		r.start_ns = base + strtoull(c, &e, 10) * 1000;
		if (*e != ',') {
			return false;
		}
		c = e + 1;
		if (*c == '-') {
			e = const_cast<char *>(c) + 1;
		} else {
			r.landed_ns = r.start_ns + strtoull(c, &e, 10) * 1000;
		}
		uint64_t v[1 + COMP_WEAVE_PF_PREDICTORS];
		for (uint64_t &x : v) {
			if (*e != ',') {
				return false;
			}
			x = strtoull(e + 1, &e, 10);
		}
		r.lag = v[0];
		for (int k = 0; k < COMP_WEAVE_PF_PREDICTORS; k++) {
			r.stated_ns[k] = v[k + 1] != 0 ? r.start_ns + v[k + 1] * 1000 : 0;
		}
		for (; *e == 'j' || *e == 'h'; e++) {
			(*e == 'j' ? r.joins : r.held_back) = true;
		}
		if (*e != ';') {
			return false;
		}
		c = e + 1;
		rows.push_back(r);
	}
	out.insert(out.end(), rows.begin(), rows.end());
	return rows.size() == COMP_WEAVE_PF_TRACE_BATCH;
}

struct Result
{
	comp_weave_pf_scores recorded = {}; //!< what the device stated
	comp_weave_pf_scores replayed = {}; //!< what this build of the predictors states
	uint64_t same = 0, compared = 0;    //!< replayed == recorded (queue and grid), after the first 64 weaves
};

/*!
 * Run @p rows (consecutive fenceValues) through a fresh comp_weave_pf. The first
 * frames differ from the device, which had learned before the trace began.
 */
inline Result
replay(const std::vector<Row> &rows, uint64_t max_horizon_ns = 200ULL * 1000 * 1000)
{
	Result res;
	std::vector<comp_weave_pf> one(1), dev(1); // zeroed; too large for the stack of some hosts
	comp_weave_pf *pf = &one[0], *rec = &dev[0];
	std::multimap<uint64_t, const Row *> arrivals; // by the fenceValue recorded last when it came
	for (const Row &r : rows) {
		if (r.landed_ns != 0) {
			arrivals.emplace(r.fence + r.lag, &r);
		}
	}
	for (size_t i = 0; i < rows.size(); i++) {
		const Row &r = rows[i];
		if (i > 0) {
			auto range = arrivals.equal_range(rows[i - 1].fence);
			for (auto it = range.first; it != range.second; ++it) {
				const Row *a = it->second;
				comp_weave_pf_report(pf, a->fence, (int64_t)a->landed_ns, r.start_ns);
				comp_weave_pf_report(rec, a->fence, (int64_t)a->landed_ns, r.start_ns);
			}
		}
		const comp_weave_pf_statement st =
		    comp_weave_pf_state_all(pf, r.start_ns, r.start_ns, r.joins, max_horizon_ns);
		comp_weave_pf_record_weave(pf, r.fence, r.start_ns, 0, &st, r.joins);
		comp_weave_pf_statement said = {};
		memcpy(said.scanout_ns, r.stated_ns, sizeof(said.scanout_ns));
		comp_weave_pf_record_weave(rec, r.fence, r.start_ns, 0, &said, r.joins);
		if (i >= 64) {
			bool same = true;
			for (int k = COMP_WEAVE_PF_GRID; k < COMP_WEAVE_PF_PREDICTORS; k++) {
				const int64_t d = (int64_t)(st.scanout_ns[k] - r.stated_ns[k]);
				same = same && d < 1000 * 1000 && d > -1000 * 1000;
			}
			res.same += same ? 1 : 0;
			res.compared++;
		}
	}
	res.replayed = comp_weave_pf_take_scores(pf);
	res.recorded = comp_weave_pf_take_scores(rec);
	return res;
}

} // namespace weave_pf_replay
