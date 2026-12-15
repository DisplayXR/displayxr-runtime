// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Command line replay of `debug.dxr.weave_pf_trace=1` log lines.
 *
 * Not part of the test suite and needs no build tree: scripts/weave_pf_replay.sh
 * compiles and runs it on a saved log.
 */

#include "weave_pf_replay.hpp"

#include <fstream>
#include <iostream>

using namespace weave_pf_replay;

static void
print_scores(const char *what, const comp_weave_pf_scores &s)
{
	static const char *const names[COMP_WEAVE_PF_PREDICTORS] = {"median", "grid", "queue"};
	printf("  %s, %llu frames:", what, (unsigned long long)s.frames);
	for (int k = 0; k < COMP_WEAVE_PF_PREDICTORS; k++) {
		const double p = s.frames != 0 ? 100.0 / (double)s.frames : 0.0;
		printf("  %s exact %.1f%% late %.1f%% early %.1f%%", names[k], s.by[k].exact * p, s.by[k].late * p,
		       s.by[k].early * p);
	}
	printf("\n");
}

static void
print_segment(const std::vector<Row> &rows)
{
	const Result res = replay(rows);
	printf("weaves %llu..%llu (%zu)\n", (unsigned long long)rows.front().fence,
	       (unsigned long long)rows.back().fence, rows.size());
	print_scores("on the device", res.recorded);
	print_scores("replayed here", res.replayed);
	printf("  replay states what the device stated: %llu of %llu weaves after the first 64\n",
	       (unsigned long long)res.same, (unsigned long long)res.compared);

	// The shortest present spacing is the refresh period to within its jitter;
	// the median of those near it is the number.
	std::vector<uint64_t> d;
	uint64_t last = 0;
	for (const Row &r : rows) {
		if (r.landed_ns != 0) {
			if (last != 0 && r.landed_ns > last) {
				d.push_back(r.landed_ns - last);
			}
			last = r.landed_ns;
		}
	}
	if (d.empty()) {
		return;
	}
	comp_weave_pf_sort_u64(d.data(), (uint32_t)d.size());
	const uint64_t shortest = d[d.size() / 20];
	size_t n = 0;
	while (n < d.size() && d[n] * 4 < shortest * 5) {
		n++;
	}
	const uint64_t p = d[n / 2];
	std::map<uint64_t, uint64_t> lags, landed;
	std::map<uint64_t, std::vector<uint64_t>> runs;
	uint64_t missing = 0, nth_run = 0, run = 0;
	std::string sequence;
	for (const Row &r : rows) {
		if (r.landed_ns == 0) {
			missing++;
			sequence += '-';
			continue;
		}
		const uint64_t nth = (r.landed_ns - r.start_ns + p - 1) / p;
		landed[nth]++;
		lags[r.lag]++;
		sequence += nth < 10 ? (char)('0' + nth) : '+';
		if (nth != nth_run) {
			if (run != 0) {
				runs[nth_run].push_back(run);
			}
			nth_run = nth;
			run = 0;
		}
		run++;
	}
	if (run != 0) {
		runs[nth_run].push_back(run);
	}
	printf("  period %.3f ms; not reported %llu; report lag in weaves:", p / 1e6, (unsigned long long)missing);
	for (const auto &l : lags) {
		printf(" %llu:%llu", (unsigned long long)l.first, (unsigned long long)l.second);
	}
	printf("\n");
	for (const auto &r : runs) {
		printf("  landed on vsync #%llu: %llu frames, runs of", (unsigned long long)r.first,
		       (unsigned long long)landed[r.first]);
		for (size_t i = 0; i < r.second.size() && i < 40; i++) {
			printf(" %llu", (unsigned long long)r.second[i]);
		}
		printf("%s\n", r.second.size() > 40 ? " ..." : "");
	}
	printf("  vsync after weave start, per weave (- = not reported):\n");
	for (size_t i = 0; i < sequence.size(); i += 100) {
		printf("    %s\n", sequence.substr(i, 100).c_str());
	}
}

int
main(int argc, char **argv)
{
	std::ifstream file;
	if (argc > 1) {
		file.open(argv[1]);
		if (!file) {
			fprintf(stderr, "cannot read %s\n", argv[1]);
			return 1;
		}
	}
	std::istream &in = argc > 1 ? (std::istream &)file : std::cin;
	std::vector<Row> rows;
	std::string line;
	bool any = false;
	while (std::getline(in, line)) {
		std::vector<Row> batch;
		if (line.find(COMP_WEAVE_PF_TRACE_TAG) == std::string::npos) {
			continue;
		}
		if (!parse_line(line, batch)) {
			fprintf(stderr, "damaged trace line skipped\n");
			continue;
		}
		if (!rows.empty() && batch.front().fence != rows.back().fence + 1) {
			print_segment(rows); // a line is missing, or another session
			rows.clear();
		}
		rows.insert(rows.end(), batch.begin(), batch.end());
		any = true;
	}
	if (!rows.empty()) {
		print_segment(rows);
	}
	if (!any) {
		fprintf(stderr, "no '%s' lines (setprop debug.dxr.weave_pf_trace 1)\n", COMP_WEAVE_PF_TRACE_TAG);
		return 1;
	}
	return 0;
}
