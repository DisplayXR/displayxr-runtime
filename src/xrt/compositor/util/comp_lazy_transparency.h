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
 * Start the policy in a known state: IDLE (@p active false, as
 * @ref comp_lazy_transparency_engage) or ACTIVE. For a policy that is
 * re-created while the content it judges stays the same — the hub moving the
 * window's output to another adapter: whether the content is opaque does not
 * depend on which output shows it, so the new display processor is told the
 * verdict the old one had, and see-through content is not woven idle while
 * the new probe catches up. The caller has just told the DP @p active.
 */
static inline void
comp_lazy_transparency_engage_as(struct comp_lazy_transparency *s, uint32_t idle_after, bool active)
{
	comp_lazy_transparency_engage(s, idle_after);
	s->active = active;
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
 * The verdict for every display processor that weaves the window: the
 * session's DP and, on a window woven per screen segment (ADR-047), each
 * segment DP. Whether the content is opaque is a property of the content, not
 * of the DP that weaves a part of it, so all of them follow one verdict.
 *
 */

//! What a caller hands a segment manager about lazy transparency this frame.
enum comp_lazy_transparency_verdict
{
	//! The caller does not run lazy transparency: segment DPs keep their
	//! transparency active (the contract's default). Zero, so a zero-
	//! initialised frame description means "not managed".
	COMP_LAZY_TRANSPARENCY_UNMANAGED = 0,
	//! The content is opaque: the DP may idle its transparency work.
	COMP_LAZY_TRANSPARENCY_VERDICT_IDLE = 1,
	//! The content carries alpha < 1: the DP runs its transparency work.
	COMP_LAZY_TRANSPARENCY_VERDICT_ACTIVE = 2,
};

/*!
 * One display processor's latch: should @p verdict be sent to it now?
 *
 * @param[in,out] sent What the DP was last told: 0 = nothing yet (a DP just
 *                     created or installed — active by the slot's contract),
 *                     else the @ref comp_lazy_transparency_verdict sent.
 *                     Reset it to 0 whenever the DP behind it changes.
 * @param verdict      This frame's verdict (UNMANAGED when the caller runs no
 *                     lazy transparency, or the client presents).
 * @param[out] out_active The value to send, when this returns true.
 * @return true when the caller must call set_transparency_active(out_active)
 *         before the DP's next weave: on the first managed frame a DP sees
 *         (it is brought to the verdict before it weaves anything) and on
 *         every change, never twice for the same verdict. An UNMANAGED frame
 *         sends nothing, except that a DP last told IDLE is told ACTIVE again,
 *         so it never stays idle once nobody judges its content.
 */
static inline bool
comp_lazy_transparency_dp_latch(int *sent, enum comp_lazy_transparency_verdict verdict, bool *out_active)
{
	if (verdict == COMP_LAZY_TRANSPARENCY_UNMANAGED) {
		if (*sent == (int)COMP_LAZY_TRANSPARENCY_VERDICT_IDLE) {
			*sent = (int)COMP_LAZY_TRANSPARENCY_VERDICT_ACTIVE;
			*out_active = true;
			return true;
		}
		return false;
	}
	if (*sent == (int)verdict) {
		return false;
	}
	*sent = (int)verdict;
	*out_active = (verdict == COMP_LAZY_TRANSPARENCY_VERDICT_ACTIVE);
	return true;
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
	/*!
	 * The switch failed; the previous chain is kept. A failed switch to the
	 * opaque chain is never tried again; a failed switch back to the composed
	 * chain is retried every @ref COMP_LAZY_PRESENT_CHAIN_RETRY_FRAMES frames,
	 * because the session then sits on the opaque chain with see-through
	 * content.
	 */
	COMP_LAZY_PRESENT_CHAIN_FAILED,
};

/*!
 * Frames (app frames and repaints) between two attempts to return to the
 * composed chain after such an attempt failed: about once a second at 60 Hz.
 * A rebuild is a swapchain teardown, so a chain that cannot be built must not
 * be retried every frame; but giving up would leave transparent content woven
 * onto an opaque chain for the rest of the session.
 */
#define COMP_LAZY_PRESENT_CHAIN_RETRY_FRAMES 60u

/*!
 * The chain policy. A session that asked for a transparent background starts
 * on the composed chain, so content that is see-through from its first frame
 * never flashes opaque. Content opaque for @ref dwell consecutive app frames
 * moves it to the opaque chain; the first frame that is not opaque moves it
 * back at once. A failed switch to the opaque chain latches: the session keeps
 * the composed chain. A failed switch back to the composed chain does not: it is
 * retried at a low rate (@ref COMP_LAZY_PRESENT_CHAIN_RETRY_FRAMES), on app
 * frames and on repaints alike, until it succeeds.
 */
struct comp_lazy_present_chain
{
	//! The policy runs. False ⟹ never switch (the chain stays as created).
	bool engaged;
	//! The chain the target presents on now: true = composed.
	bool composed;
	//! A switch to the opaque chain failed; stay composed for the rest of the session.
	bool failed;
	//! Frames left before the next attempt to return to the composed chain
	//! (0 = none pending: ask at once). Set by a failed switch to composed.
	uint32_t retry_wait;
	//! Consecutive failed switches to the composed chain (0 = none). The caller
	//! warns when it becomes 1 and when a switch succeeds with it non-zero.
	uint32_t composed_failures;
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
	s->retry_wait = 0;
	s->composed_failures = 0;
	s->opaque_run = 0;
	s->dwell = dwell != 0 ? dwell : COMP_LAZY_PRESENT_CHAIN_DWELL_FRAMES;
}

/*!
 * App frames a carried "opaque" state must be confirmed on a re-created
 * chain before it moves to the opaque chain again (see
 * @ref comp_lazy_present_chain_carry_opaque): long enough for the new alpha
 * probe to have returned verdicts (it probes every 4th frame while idle and a
 * verdict is about one frame old), far shorter than the full dwell.
 */
#define COMP_LAZY_PRESENT_CHAIN_CARRY_FRAMES 12u

/*!
 * The chain was re-created on another output (the hub moved to the adapter of
 * the window's new screen) while the session presented on the opaque chain
 * with opaque content: the content did not change with the output, so the new
 * chain, created composed, goes opaque after @p confirm consecutive opaque app
 * frames (0 = @ref COMP_LAZY_PRESENT_CHAIN_CARRY_FRAMES) instead of the full
 * dwell. The confirmation is the ordinary rule: one frame with alpha resets
 * the count to a full dwell. Call right after
 * @ref comp_lazy_present_chain_engage; a no-op unless engaged and composed.
 */
static inline void
comp_lazy_present_chain_carry_opaque(struct comp_lazy_present_chain *s, uint32_t confirm)
{
	if (!s->engaged || !s->composed || s->failed) {
		return;
	}
	uint32_t c = confirm != 0 ? confirm : COMP_LAZY_PRESENT_CHAIN_CARRY_FRAMES;
	if (c > s->dwell) {
		c = s->dwell;
	}
	s->opaque_run = s->dwell - c;
}

/*!
 * On the opaque chain with content that needs the composed one: ask for the
 * switch now, unless a failed attempt is still waiting out its retry interval.
 * Counts the interval down by one frame.
 */
static inline enum comp_lazy_present_chain_action
comp_lazy_present_chain_back_to_composed(struct comp_lazy_present_chain *s)
{
	if (s->retry_wait > 0) {
		s->retry_wait--;
		return COMP_LAZY_PRESENT_CHAIN_STAY;
	}
	return COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED;
}

/*!
 * Feed one app frame: is its content opaque
 * (@ref comp_lazy_present_chain_content_opaque)? Returns the switch the caller must
 * attempt before presenting, then report with
 * @ref comp_lazy_present_chain_done. The state changes only there, so a
 * deferred switch is asked for again on the next frame. Never call on a
 * repaint: use @ref comp_lazy_present_chain_repaint there.
 */
static inline enum comp_lazy_present_chain_action
comp_lazy_present_chain_update(struct comp_lazy_present_chain *s, bool content_opaque)
{
	if (!s->engaged || s->failed) {
		return COMP_LAZY_PRESENT_CHAIN_STAY;
	}
	if (!s->composed) {
		if (content_opaque) {
			if (s->retry_wait > 0) {
				s->retry_wait--;
			}
			return COMP_LAZY_PRESENT_CHAIN_STAY;
		}
		return comp_lazy_present_chain_back_to_composed(s);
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

/*!
 * Feed one repaint. A repaint replays a frame rather than producing one, so it
 * never advances the opaque dwell and never asks for the opaque chain; it only
 * asks to return to the composed chain, so a pending, deferred or retried
 * switch back does not wait for an app frame that may never come (an app that
 * stopped submitting is repainted from its last frame). Report the result with
 * @ref comp_lazy_present_chain_done as for an app frame.
 */
static inline enum comp_lazy_present_chain_action
comp_lazy_present_chain_repaint(struct comp_lazy_present_chain *s, bool content_opaque)
{
	if (!s->engaged || s->failed || s->composed) {
		return COMP_LAZY_PRESENT_CHAIN_STAY;
	}
	if (content_opaque) {
		if (s->retry_wait > 0) {
			s->retry_wait--;
		}
		return COMP_LAZY_PRESENT_CHAIN_STAY;
	}
	return comp_lazy_present_chain_back_to_composed(s);
}

//! Record how the switch @p action asked for by the last update or repaint went.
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
		s->retry_wait = 0;
		if (s->composed) {
			s->composed_failures = 0;
		}
		break;
	case COMP_LAZY_PRESENT_CHAIN_DEFERRED: break;
	case COMP_LAZY_PRESENT_CHAIN_FAILED:
		s->opaque_run = 0;
		if (action == COMP_LAZY_PRESENT_CHAIN_TO_COMPOSED) {
			// Still on the opaque chain with see-through content: retry later.
			s->composed_failures++;
			s->retry_wait = COMP_LAZY_PRESENT_CHAIN_RETRY_FRAMES;
		} else {
			// Still on the composed chain, which is correct for any content.
			s->failed = true;
		}
		break;
	}
}

/*
 *
 * Lazy present chain: is the WINDOW's content opaque? The atlas is not all a
 * window presents: a 2D plane composited over the weave can leave the window
 * see-through where the atlas is opaque.
 *
 */

//! What the 2D plane's probe last said.
enum comp_lazy_plane_verdict
{
	//! No plane of this session has been judged yet. Zero, so a zero-
	//! initialised state starts here.
	COMP_LAZY_PLANE_VERDICT_NONE = 0,
	//! The composited plane leaves no pixel see-through.
	COMP_LAZY_PLANE_VERDICT_OPAQUE,
	//! It leaves at least one pixel see-through.
	COMP_LAZY_PLANE_VERDICT_SEE_THROUGH,
};

//! Everything the plane's verdict is a function of. The seqs are content
//! generations: equal means the same pixels.
struct comp_lazy_plane_key
{
	uint64_t plane_seq;
	uint64_t mask_seq;
	uint32_t mask_kind;
	uint32_t region_w;
	uint32_t region_h;
};

/*!
 * Composited frames between two probes of a plane that already has a verdict.
 * A plane that changes on every frame (a video, an animated HUD) is probed at
 * the atlas probe's idle cadence, one that was still is probed on the frame it
 * changes.
 */
#define COMP_LAZY_PLANE_PROBE_INTERVAL 4u

/*!
 * When to probe the 2D plane, and what the last probe said. Zero-initialise.
 * A plane is probed when its key changes, never while it stays the same. The
 * verdict lags the plane by the probe's readback, like the atlas's; until the
 * new one arrives the last one stands, also across frames without a plane, so
 * a plane that changes or comes back without its opacity changing costs no
 * chain switch.
 */
struct comp_lazy_plane
{
	enum comp_lazy_plane_verdict verdict;
	bool have_key;                  //!< @ref key was probed
	struct comp_lazy_plane_key key; //!< the last probed plane
	uint32_t wait;                  //!< frames before the next probe may run
};

//! Once per composited plane (app frames and repaints): should it be probed?
static inline bool
comp_lazy_plane_probe_due(struct comp_lazy_plane *p, const struct comp_lazy_plane_key *key)
{
	if (p->wait > 0) {
		p->wait--;
	}
	if (p->have_key && p->key.plane_seq == key->plane_seq && p->key.mask_seq == key->mask_seq &&
	    p->key.mask_kind == key->mask_kind && p->key.region_w == key->region_w &&
	    p->key.region_h == key->region_h) {
		return false;
	}
	return p->verdict == COMP_LAZY_PLANE_VERDICT_NONE || p->wait == 0;
}

//! The probe @ref comp_lazy_plane_probe_due asked for was recorded. Not called
//! when it could not be, so it is asked for again.
static inline void
comp_lazy_plane_probe_recorded(struct comp_lazy_plane *p, const struct comp_lazy_plane_key *key)
{
	p->have_key = true;
	p->key = *key;
	p->wait = COMP_LAZY_PLANE_PROBE_INTERVAL;
}

//! A probe's verdict arrived.
static inline void
comp_lazy_plane_result(struct comp_lazy_plane *p, bool see_through)
{
	p->verdict = see_through ? COMP_LAZY_PLANE_VERDICT_SEE_THROUGH : COMP_LAZY_PLANE_VERDICT_OPAQUE;
}

/*!
 * The probe was re-created (the hub moved to another adapter) and its unread
 * verdicts are lost. The content did not change, so the last verdict stands;
 * the plane is probed again at once.
 */
static inline void
comp_lazy_plane_reprobe(struct comp_lazy_plane *p)
{
	p->have_key = false;
	p->wait = 0;
}

/*!
 * The input of @ref comp_lazy_present_chain_update and
 * @ref comp_lazy_present_chain_repaint: nothing the window presents carries
 * alpha < 1.
 *
 * @param atlas_opaque The atlas is known to be opaque (lazy transparency IDLE).
 * @param plane_blends This frame composites a 2D plane that can leave an
 *                     opaque weave see-through.
 * @param plane        The plane's verdict; none yet counts as see-through.
 */
static inline bool
comp_lazy_present_chain_content_opaque(bool atlas_opaque, bool plane_blends, const struct comp_lazy_plane *plane)
{
	return atlas_opaque && (!plane_blends || plane->verdict == COMP_LAZY_PLANE_VERDICT_OPAQUE);
}

/*
 *
 * Lazy present chain, make before break: when the chain a switch replaced
 * may be retired.
 *
 */

/*!
 * Successful presents the new chain must make before the old one is retired,
 * when there is no frame-statistics proof that its first frame is on screen.
 *
 * Waitable chain at max frame latency @p max_latency (L): the new chain's
 * semaphore starts with L tokens and gets one back when DWM picks a present
 * up, and every app frame waits for a token before it is woven. Present L+1
 * therefore cannot be made before present 1 has been picked up; by the time
 * it returns, the first frame is latched for a composition that comes before
 * the retire can take effect. Never fewer than 2.
 *
 * No waitable (DXR_LATE_WEAVE=0, two buffers): present 3 renders into the
 * buffer present 1 used, which DXGI hands back only once DWM has moved off it,
 * so present 1 has been shown.
 */
static inline uint32_t
comp_lazy_present_chain_retire_presents(bool waitable, uint32_t max_latency)
{
	if (!waitable) {
		return 3u;
	}
	const uint32_t n = max_latency + 1u;
	return n < 2u ? 2u : n;
}

/*!
 * May the old chain be retired after this successful present on the new one?
 *
 * @param presents       Successful presents on the new chain so far (this one included).
 * @param needed         @ref comp_lazy_present_chain_retire_presents.
 * @param displayed      The new chain's frame statistics show its first present on screen.
 * @param since_first_ns Time from the new chain's first successful present to this one.
 * @param period_ns      Display period; 0 = unknown (60 Hz is assumed).
 *
 * Without the statistics proof, the present count must be reached AND two
 * display periods must have passed since the first present, so that repaints
 * (which do not always wait for a token) cannot reach the count early.
 */
static inline bool
comp_lazy_present_chain_retire_ready(
    uint32_t presents, uint32_t needed, bool displayed, uint64_t since_first_ns, uint64_t period_ns)
{
	if (presents == 0) {
		return false;
	}
	if (displayed) {
		return true;
	}
	const uint64_t p = period_ns != 0 ? period_ns : 16666667ull;
	return presents >= needed && since_first_ns >= 2u * p;
}

#ifdef __cplusplus
}
#endif
