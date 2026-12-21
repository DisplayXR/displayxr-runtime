// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Lazy-transparency policy: when to tell the display processor that a
 *         transparency-capable session's content is actually transparent.
 *
 * Pure state machine, header-only, no graphics API — the measurement lives in
 * the compositor (a per-frame alpha probe of the atlas), the resources live in
 * the display processor, and this file is only the debounce between them, so
 * every backend that grows a probe runs the SAME policy and it can be unit
 * tested without a GPU.
 *
 * - **Start ACTIVE on the first transparent verdict.** One transparent verdict
 *   is enough: the cost of reacting late is a frame whose transparent
 *   background weaves opaque.
 * - **Go IDLE only after @ref COMP_LAZY_TRANSPARENCY_IDLE_FRAMES consecutive
 *   opaque verdicts.** Stopping and restarting a desktop capture is not free
 *   (a D-Bus session and a PipeWire stream on Linux), so a user toggling
 *   transparency back and forth, or content that flickers a transparent pixel
 *   now and then, must not thrash it.
 * - **The initial state is IDLE.** The compositor declares idle to the DP
 *   before it enables transparency, so a session that starts opaque never
 *   starts the capture at all.
 *
 * @ingroup comp_util
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Consecutive fully-opaque app frames before the DP is told to idle (~1 s at 60 Hz).
#define COMP_LAZY_TRANSPARENCY_IDLE_FRAMES 60u

enum comp_lazy_transparency_transition
{
	COMP_LAZY_TRANSPARENCY_NONE = 0,
	COMP_LAZY_TRANSPARENCY_TO_ACTIVE,
	COMP_LAZY_TRANSPARENCY_TO_IDLE,
};

struct comp_lazy_transparency
{
	//! The policy is running: the DP supports the slot and the session is
	//! transparency-capable. False ⟹ never probe, DP stays active (legacy).
	bool engaged;
	//! What the DP was last told.
	bool active;
	//! Consecutive opaque verdicts while active.
	uint32_t opaque_run;
	//! Opaque verdicts required to idle; 0 ⟹ COMP_LAZY_TRANSPARENCY_IDLE_FRAMES.
	uint32_t idle_after;
};

//! Start the policy in the IDLE state (the caller has just told the DP so).
static inline void
comp_lazy_transparency_engage(struct comp_lazy_transparency *s, uint32_t idle_after)
{
	s->engaged = true;
	s->active = false;
	s->opaque_run = 0;
	s->idle_after = idle_after != 0 ? idle_after : COMP_LAZY_TRANSPARENCY_IDLE_FRAMES;
}

/*!
 * Feed one app frame's verdict. Returns the transition the caller must forward
 * to the DP, if any. Call once per APP frame — never on a repaint, which
 * replays a frame rather than producing one.
 */
static inline enum comp_lazy_transparency_transition
comp_lazy_transparency_update(struct comp_lazy_transparency *s, bool transparent)
{
	if (!s->engaged) {
		return COMP_LAZY_TRANSPARENCY_NONE;
	}
	if (transparent) {
		s->opaque_run = 0;
		if (!s->active) {
			s->active = true;
			return COMP_LAZY_TRANSPARENCY_TO_ACTIVE;
		}
		return COMP_LAZY_TRANSPARENCY_NONE;
	}
	if (!s->active) {
		return COMP_LAZY_TRANSPARENCY_NONE;
	}
	if (++s->opaque_run >= s->idle_after) {
		s->active = false;
		s->opaque_run = 0;
		return COMP_LAZY_TRANSPARENCY_TO_IDLE;
	}
	return COMP_LAZY_TRANSPARENCY_NONE;
}


/*
 *
 * Lazy present chain: which swapchain a transparency-capable session presents
 * on, following the verdict above.
 *
 */

/*!
 * App frames the content must stay opaque, continuously, before the session
 * moves from the composed (DComp, premultiplied) chain to the opaque HWND flip
 * chain: 2 s at 60 Hz. Much longer than @ref COMP_LAZY_TRANSPARENCY_IDLE_FRAMES
 * because a chain switch is a swapchain teardown and rebuild, not a flag.
 */
#define COMP_LAZY_PRESENT_CHAIN_DWELL_FRAMES 120u

enum comp_lazy_present_chain_action
{
	COMP_LAZY_PRESENT_CHAIN_STAY = 0,
	//! Rebuild the target as the opaque HWND flip chain.
	COMP_LAZY_PRESENT_CHAIN_TO_OPAQUE,
	//! Rebuild the target as the composed chain.
	COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED,
};

enum comp_lazy_present_chain_result
{
	//! The target now presents on the requested chain.
	COMP_LAZY_PRESENT_CHAIN_SWITCHED = 0,
	//! Nothing was touched (the chain was busy); ask again next frame.
	COMP_LAZY_PRESENT_CHAIN_DEFERRED,
	//! The switch failed; the previous chain is kept. Never try again.
	COMP_LAZY_PRESENT_CHAIN_FAILED,
};

/*!
 * The chain policy. A session that asked for a transparent background starts
 * on the composed chain, so content that is see-through from its first frame
 * never flashes opaque. Content opaque for @ref dwell consecutive app frames
 * moves it to the opaque chain; the first frame that is not opaque moves it
 * back at once. A failed switch latches: the session keeps the chain it has.
 */
struct comp_lazy_present_chain
{
	//! The policy runs. False ⟹ never switch (the chain stays as created).
	bool engaged;
	//! The chain the target presents on now: true = composed.
	bool composed;
	//! A switch failed; stay on @ref composed for the rest of the session.
	bool failed;
	//! Consecutive opaque app frames while composed (capped at @ref dwell).
	uint32_t opaque_run;
	//! Opaque frames required; 0 at engage ⟹ COMP_LAZY_PRESENT_CHAIN_DWELL_FRAMES.
	uint32_t dwell;
};

//! Start the policy on the composed chain (the target was created composed).
static inline void
comp_lazy_present_chain_engage(struct comp_lazy_present_chain *s, uint32_t dwell)
{
	s->engaged = true;
	s->composed = true;
	s->failed = false;
	s->opaque_run = 0;
	s->dwell = dwell != 0 ? dwell : COMP_LAZY_PRESENT_CHAIN_DWELL_FRAMES;
}

/*!
 * Feed one app frame: is its content opaque (the lazy verdict is IDLE and
 * nothing else on the frame carries alpha)? Returns the switch the caller must
 * attempt before presenting, then report with
 * @ref comp_lazy_present_chain_done. The state changes only there, so a
 * deferred switch is asked for again on the next frame. Never call on a
 * repaint.
 */
static inline enum comp_lazy_present_chain_action
comp_lazy_present_chain_update(struct comp_lazy_present_chain *s, bool content_opaque)
{
	if (!s->engaged || s->failed) {
		return COMP_LAZY_PRESENT_CHAIN_STAY;
	}
	if (!s->composed) {
		return content_opaque ? COMP_LAZY_PRESENT_CHAIN_STAY : COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED;
	}
	if (!content_opaque) {
		s->opaque_run = 0;
		return COMP_LAZY_PRESENT_CHAIN_STAY;
	}
	if (s->opaque_run < s->dwell) {
		s->opaque_run++;
	}
	return s->opaque_run >= s->dwell ? COMP_LAZY_PRESENT_CHAIN_TO_OPAQUE : COMP_LAZY_PRESENT_CHAIN_STAY;
}

//! Record how the switch @p action asked for by the last update went.
static inline void
comp_lazy_present_chain_done(struct comp_lazy_present_chain *s,
                             enum comp_lazy_present_chain_action action,
                             enum comp_lazy_present_chain_result result)
{
	if (action == COMP_LAZY_PRESENT_CHAIN_STAY) {
		return;
	}
	switch (result) {
	case COMP_LAZY_PRESENT_CHAIN_SWITCHED:
		s->composed = (action == COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED);
		s->opaque_run = 0;
		break;
	case COMP_LAZY_PRESENT_CHAIN_DEFERRED: break;
	case COMP_LAZY_PRESENT_CHAIN_FAILED:
		s->failed = true;
		s->opaque_run = 0;
		break;
	}
}

#ifdef __cplusplus
}
#endif
