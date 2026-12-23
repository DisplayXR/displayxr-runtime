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

TEST_CASE("horizon terms: a composed chain is one period later from its first frame")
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

TEST_CASE("horizon terms: they belong to a chain generation")
{
	weave_latency_log log;
	weave_chain_mode_probe mode;

	mode.follow_chain(&log, 7);
	mode.gate.composed = 0;
	seed_direct(log, 2);
	log.po_set_mode_periods(1);

	// The same chain: nothing changes.
	mode.follow_chain(&log, 7);
	CHECK(mode.gate.composed == 0);
	CHECK(log.po_mode == 1);
	CHECK(log.q_bound_qpc() != 0);

	// The next chain, whatever its address: unknown mode, no term, no bound.
	mode.follow_chain(&log, 8);
	CHECK(mode.gen == 8);
	CHECK(mode.gate.composed == -1);
	CHECK(log.po_mode == 0);
	CHECK(log.q_bound_qpc() == 0);
	CHECK(log.issued_pc == 0);
	CHECK(log.last_sync_pc == 0);
	CHECK(log.q_streak == 0);
}

TEST_CASE("horizon terms: a zero-filled probe does not read 'direct scanout'")
{
	alignas(weave_chain_mode_probe) unsigned char raw[sizeof(weave_chain_mode_probe)];
	memset(raw, 0, sizeof(raw));
	auto *mode = reinterpret_cast<weave_chain_mode_probe *>(raw);
	weave_latency_log log;
	mode->follow_chain(&log, 1);
	CHECK(mode->gate.composed == -1);
}

TEST_CASE("horizon terms: another output forgets them, a deeper queue is not added twice")
{
	weave_latency_log log;
	seed_direct(log, 2);
	log.po_applied = 1;
	log.grid_forget();
	CHECK(log.q_direct == 0);
	CHECK(log.last_sync_pc == 0);
	CHECK(log.po_applied == 1); // learned: moves with po_shift only

	log.po_shift(+1);
	CHECK(log.po_applied == 1); // the mode term or the queue bound supplies it
	log.po_shift(-1);
	CHECK(log.po_applied == 0);
}
