// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Unit tests for the forward horizon's known terms (presentation mode and
 *         present queue) and for whose chain they belong to. No device, no window.
 */

#include "catch_amalgamated.hpp"

#include "util/u_logging.h"
#include "os/os_time.h"
#include "util/comp_weave_latency_win.h"

#include <cstring>

//! A log that has seen a grid and a queue of @p gap presents on a direct chain.
static void
seed_direct(weave_latency_log &log, uint32_t gap)
{
	LARGE_INTEGER f, now;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&now);
	log.refresh_period_qpc = (uint64_t)f.QuadPart / 60;
	log.last_sync_qpc = (uint64_t)now.QuadPart - 10;
	log.last_sync_pc = 1000;
	log.issued_pc = 1000 + gap - 1;
	log.q_set_direct(true);
	log.q_streak = weave_latency_log::Q_STREAK_MIN;
}

//! @p n presents shown in one presentation mode.
static void
read_mode(weave_latency_log &log, bool direct, int n)
{
	for (int i = 0; i < n; i++) {
		log.note_mode_reading(direct, log.hm_last_pc + 1);
	}
}

static const uint64_t PERIOD_NS = 16666667;

//! @p n resolved weaves that missed by @p k periods.
static void
resolve(weave_latency_log &log, int k, int n)
{
	for (int i = 0; i < n; i++) {
		log.po_armed_total++;
		log.po_observe(k, PERIOD_NS);
	}
}

//! A log whose loop may learn, a long time after its last step.
static void
allow_loop(weave_latency_log &log)
{
	log.po_enabled = weave_latency_log::PO_ON;
	log.po_coverage_ok = true;
	log.po_armed_total = 100000;
	log.po_last_change_armed = 0;
}

TEST_CASE("horizon terms: the queue bound is one period per present in the queue")
{
	weave_latency_log log;
	seed_direct(log, 2);
	CHECK(log.q_bound_qpc() == log.last_sync_qpc + 2 * log.refresh_period_qpc);

	// A run is needed first, and a gap beyond the maximum never qualifies.
	log.q_streak = weave_latency_log::Q_STREAK_MIN - 1;
	CHECK(log.q_bound_qpc() == 0);
	seed_direct(log, weave_latency_log::Q_GAP_MAX + 1);
	CHECK(log.q_bound_qpc() == 0);

	// Not on a composed (or unknown, or unsynced) chain.
	seed_direct(log, 2);
	log.q_set_direct(false);
	CHECK(log.q_bound_qpc() == 0);
}

TEST_CASE("horizon terms: one gap out of range suspends the bound, a run of them ends it")
{
	const uint32_t RUN = weave_latency_log::Q_STREAK_MIN;
	weave_latency_log log;
	seed_direct(log, 2);
	const uint32_t good = log.issued_pc;
	const uint32_t bad = log.last_sync_pc + 7; // a resize: gap 8

	log.issued_pc = bad;
	log.q_note_gap();
	CHECK(log.q_bound_qpc() == 0);
	log.issued_pc = good;
	log.q_note_gap();
	CHECK(log.q_bound_qpc() != 0); // back on the next weave, not 30 later

	log.issued_pc = bad;
	for (uint32_t i = 0; i < RUN; i++) {
		log.q_note_gap();
	}
	log.issued_pc = good;
	log.q_note_gap();
	CHECK(log.q_bound_qpc() == 0);
	for (uint32_t i = 1; i < RUN; i++) {
		log.q_note_gap();
	}
	CHECK(log.q_bound_qpc() != 0);

	// An arm that only dips into range now and then never qualifies.
	log.q_streak = 0;
	for (int i = 0; i < 1000; i++) {
		log.issued_pc = (i % RUN) == 0 ? bad : good;
		log.q_note_gap();
		REQUIRE(log.q_bound_qpc() == 0);
	}
}

TEST_CASE("horizon terms: a composed chain is one period later")
{
	weave_latency_log log;
	seed_direct(log, 1);
	log.q_set_direct(false);
	const uint64_t at = log.last_sync_qpc + log.refresh_period_qpc / 4;
	const uint64_t direct = log.scanout_qpc_for_weave_at(at);
	log.po_set_mode_periods(1);
	CHECK(log.scanout_qpc_for_weave_at(at) == direct + log.refresh_period_qpc);

	// The loop may take the term back; the take-back does not outlive the mode.
	log.po_enabled = weave_latency_log::PO_ON;
	log.po_applied = -1;
	CHECK(log.po_total() == 0);
	log.po_set_mode_periods(0);
	CHECK(log.po_applied == 0);
	CHECK(log.po_total() == 0);
}

TEST_CASE("horizon terms: a mode counts after a short run of shown presents, both ways")
{
	const int RUN = (int)weave_latency_log::HM_CONFIRM;
	weave_latency_log log;

	// An opaque chain, composed for its first presents only.
	read_mode(log, false, RUN - 1);
	read_mode(log, true, RUN - 1);
	CHECK(log.po_mode == 0);
	CHECK(log.hm_mode == weave_latency_log::HM_UNKNOWN);
	read_mode(log, true, 1);
	CHECK(log.hm_mode == weave_latency_log::HM_DIRECT);
	CHECK(log.po_mode == 0);

	// A chain that stays composed, and back: the same run each way.
	read_mode(log, false, RUN - 1);
	CHECK(log.po_mode == 0);
	read_mode(log, false, 1);
	CHECK(log.po_mode == 1);
	read_mode(log, true, RUN - 1);
	CHECK(log.po_mode == 1);
	read_mode(log, true, 1);
	CHECK(log.po_mode == 0);

	// The same present read again is no news.
	for (int i = 0; i < 100; i++) {
		log.note_mode_reading(false, log.hm_last_pc);
		log.note_mode_reading(false, 0);
	}
	CHECK(log.hm_mode == weave_latency_log::HM_DIRECT);
}

TEST_CASE("horizon terms: an offset learned at one queue depth is not handed at another")
{
	weave_latency_log log;
	allow_loop(log);
	log.po_set_depth(1);
	log.po_set_mode_periods(1);
	resolve(log, 0, 100); // depth 1: the mode term is all there is
	CHECK(log.po_total() == 1);

	// Deeper: one more period, learned at once and then verified.
	log.po_set_depth(2);
	CHECK(log.po_total() == 1);
	resolve(log, 1, 33);
	CHECK(log.po_total() == 2);
	resolve(log, 0, 100);

	// Back: right on the first weave. And deeper again: the same.
	log.po_set_depth(1);
	CHECK(log.po_total() == 1);
	log.po_set_depth(2);
	CHECK(log.po_total() == 2);
}

TEST_CASE("horizon terms: a step taken just before the depth change does not become the old depth's")
{
	weave_latency_log log;
	allow_loop(log);
	log.po_set_depth(1);
	log.po_set_mode_periods(1);
	resolve(log, 0, 100);

	// The frames slow down first, the governor follows a second later.
	resolve(log, 1, 33);
	CHECK(log.po_total() == 2);
	resolve(log, 0, 40);
	log.po_set_depth(2);
	CHECK(log.po_total() == 2); // never verified here: keeps the offset
	resolve(log, 0, 100);
	log.po_set_depth(1);
	CHECK(log.po_total() == 1);
}

TEST_CASE("horizon terms: a change of state buys one step, not more")
{
	weave_latency_log log;
	allow_loop(log);
	log.po_set_depth(1);
	log.po_last_change_armed = log.po_armed_total; // a step was just taken
	resolve(log, 1, 200);
	CHECK(log.po_applied == 0); // the epoch distance holds

	log.po_set_depth(2);
	resolve(log, 1, 200);
	CHECK(log.po_applied == 1); // one step, the second waits again

	// Without coverage not even that one.
	log.po_set_depth(3);
	log.po_coverage_ok = false;
	resolve(log, 1, 200);
	CHECK(log.po_applied == 1);
}

TEST_CASE("horizon terms: a mode change does not carry an offset that may be the same period")
{
	weave_latency_log log;
	allow_loop(log);
	log.po_set_depth(1);
	resolve(log, 1, 33); // learned while the mode was not known
	CHECK(log.po_total() == 1);
	log.po_set_mode_periods(1);
	CHECK(log.po_total() == 1);
}

TEST_CASE("horizon terms: the owner's queue depth holds until the queue itself can be read")
{
	weave_latency_log log;
	log.po_enabled = weave_latency_log::PO_ON;
	log.follow_chain(1, 1);
	CHECK(log.po_total() == 1); // on the first weave, nothing read yet

	// The later of the two known terms, never their sum.
	log.po_set_mode_periods(1);
	CHECK(log.po_total() == 1);
	log.po_set_mode_periods(0);

	// The bound takes over: a drained queue is not a period late.
	const int start = log.q_start;
	seed_direct(log, 1);
	CHECK(log.q_bound_qpc() != 0);
	CHECK(log.po_total() == 0);
	// ... and it stands in again for a weave the bound cannot judge.
	log.issued_pc = log.last_sync_pc + 7;
	CHECK(log.po_total() == start);

	// The loop can take it back.
	log.po_applied = -1;
	CHECK(log.po_total() == 0);
	log.po_applied = 0;

	// Two epochs the join does not reach: the start value goes too.
	for (int v = 0; v < 2; v++) {
		log.po_cov_armed = weave_latency_log::PO_EPOCH_ARMED;
		log.po_cov_resolved = 0;
		log.po_epoch_close();
	}
	CHECK(log.po_refused);
	CHECK(log.po_total() == 0);
}

TEST_CASE("horizon terms: they belong to a chain generation")
{
	weave_latency_log log;

	log.follow_chain(7, 0);
	seed_direct(log, 2);
	read_mode(log, false, (int)weave_latency_log::HM_CONFIRM);
	log.q_set_direct(true);
	log.q_streak = weave_latency_log::Q_STREAK_MIN;
	log.po_set_depth(1);
	allow_loop(log);
	log.po_applied = 1;
	resolve(log, 0, 100);

	// The same chain: nothing changes.
	log.follow_chain(7, 0);
	CHECK(log.hm_mode == weave_latency_log::HM_COMPOSED);
	CHECK(log.po_mode == 1);
	CHECK(log.po_applied == 1);
	CHECK(log.q_bound_qpc() != 0);

	// The next chain, whatever its address: unknown mode, no term, no bound,
	// nothing learned or verified.
	log.follow_chain(8, 1);
	CHECK(log.chain_gen == 8);
	CHECK(log.hm_mode == weave_latency_log::HM_UNKNOWN);
	CHECK(log.po_mode == 0);
	CHECK(log.po_applied == 0);
	CHECK(log.q_bound_qpc() == 0);
	CHECK(log.issued_pc == 0);
	CHECK(log.last_sync_pc == 0);
	CHECK(log.q_start == 1);
	log.po_set_depth(1);
	log.po_set_mode_periods(1);
	CHECK(log.po_applied == 0);
}

TEST_CASE("horizon terms: a zero-filled log knows nothing")
{
	alignas(weave_latency_log) static unsigned char raw[sizeof(weave_latency_log)];
	memset(raw, 0, sizeof(raw));
	const auto *log = reinterpret_cast<const weave_latency_log *>(raw);
	CHECK(log->hm_mode == weave_latency_log::HM_UNKNOWN);
	CHECK(log->po_total() == 0);
	CHECK(log->q_bound_qpc() == 0);
}

TEST_CASE("horizon terms: another output forgets them")
{
	weave_latency_log log;
	log.follow_chain(3, 1);
	seed_direct(log, 2);
	log.po_applied = 1;
	log.grid_forget();
	CHECK(log.q_direct == 0);
	CHECK(log.last_sync_pc == 0);
	CHECK(log.po_applied == 0);

	// The queue of the next chain is told with it, not shifted on top.
	log.po_shift(+1);
	CHECK(log.po_applied == 0);
	log.follow_chain(4, 1);
	CHECK(log.po_total() == 1);
}
