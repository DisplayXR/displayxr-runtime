// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Transport policy for the #918 bridge planes — pure, and therefore
 *         testable.
 * @ingroup comp_xbridge
 *
 * The plane transport's correctness is not in the D3D12 calls; it is in four
 * decisions taken around them, and every one of the #918 review's plane findings
 * was one of those decisions being made inline, differently, at more than one
 * site:
 *
 *   - **F3** stamped a slot VALID because it held some pixels, when what the
 *     consume half needs to know is whether it holds THESE pixels.
 *   - **F4** accumulated a dirty box that only ever covered where content IS,
 *     never where it WAS, so a shrink left ghosts nothing would refresh.
 *   - **F5/F6** clamped a copy box to the panel at one site and to the source at
 *     another, when the answer is min(source, allocation) at both — and an
 *     over-range box is silently DROPPED by the copy queue rather than failing.
 *
 * So the decisions live here, named, free of every graphics type, and covered by
 * `tests/tests_comp_xbridge_plane_policy.cpp`. The bridge calls them; it does not
 * restate them.
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

/*
 * Store/load ordering for the slot labels (`slot_seq` / `slot_prev_seq`), which
 * the submit thread writes while the weave thread reads them. They are plain
 * uint64_t, like the recipe stamps next to them, published under the fence
 * discipline the bridge already uses for those: a release fence between the
 * writer's stores, an acquire fence between the reader's loads. Each field is
 * a naturally aligned 64-bit word, so a load sees either the old or the new
 * value, never a torn one (x64 and ARM64); the fences add the ORDER, which is
 * the part a plain store lacks: without them the compiler may sink the alias
 * store below the label store, or hoist the reader's alias load above its
 * label load, and a reader could then see the new label without its alias.
 */
#ifdef __cplusplus
#include <atomic>
#define XB_PLANE_RELEASE_FENCE() std::atomic_thread_fence(std::memory_order_release)
#define XB_PLANE_ACQUIRE_FENCE() std::atomic_thread_fence(std::memory_order_acquire)
#elif defined(_MSC_VER)
#include <intrin.h>
// x86/x64 (TSO): the hardware keeps store and load order; stop the compiler.
#define XB_PLANE_RELEASE_FENCE() _ReadWriteBarrier()
#define XB_PLANE_ACQUIRE_FENCE() _ReadWriteBarrier()
#else
#define XB_PLANE_RELEASE_FENCE() __atomic_thread_fence(__ATOMIC_RELEASE)
#define XB_PLANE_ACQUIRE_FENCE() __atomic_thread_fence(__ATOMIC_ACQUIRE)
#endif

#ifdef __cplusplus
extern "C" {
#endif

//! A rectangle in plane-source pixels. `w == 0 || h == 0` means "empty".
struct xb_plane_box
{
	int32_t x, y;
	uint32_t w, h;
};

//! What a frame's submit should do with one plane.
enum xb_plane_action
{
	//! Record both copy legs for the box @ref xb_plane_decide resolved.
	XB_PLANE_COPY,
	//! The slot already holds exactly this content generation and owes nothing.
	//! Not an optimisation — a full-window RGBA plane at 4K60 is 1.99 GB/s.
	XB_PLANE_SKIP_UNCHANGED,
	//! The bandwidth gate has this plane on half rate and this is the off seq.
	XB_PLANE_SKIP_HALF_RATE,
	//! Nothing transportable: the box came out empty against the extents.
	XB_PLANE_SKIP_EMPTY,
};

//! True when @p b covers no pixels.
static inline bool
xb_plane_box_empty(const struct xb_plane_box *b)
{
	return b == 0 || b->w == 0 || b->h == 0;
}

/*!
 * Fold @p add into @p acc (bounding-box union). An empty @p add changes nothing;
 * an empty @p acc becomes @p add.
 */
static inline void
xb_plane_box_union(struct xb_plane_box *acc, const struct xb_plane_box *add)
{
	if (xb_plane_box_empty(add)) {
		return;
	}
	if (xb_plane_box_empty(acc)) {
		*acc = *add;
		return;
	}
	const int32_t x0 = acc->x < add->x ? acc->x : add->x;
	const int32_t y0 = acc->y < add->y ? acc->y : add->y;
	const int32_t ax1 = acc->x + (int32_t)acc->w;
	const int32_t ay1 = acc->y + (int32_t)acc->h;
	const int32_t bx1 = add->x + (int32_t)add->w;
	const int32_t by1 = add->y + (int32_t)add->h;
	const int32_t x1 = ax1 > bx1 ? ax1 : bx1;
	const int32_t y1 = ay1 > by1 ? ay1 : by1;
	acc->x = x0;
	acc->y = y0;
	acc->w = (uint32_t)(x1 - x0);
	acc->h = (uint32_t)(y1 - y0);
}

//! Clip @p b into [0, @p lim_w) x [0, @p lim_h). Returns an empty box when the
//! intersection is empty.
static inline struct xb_plane_box
xb_plane_box_clamp(const struct xb_plane_box *b, uint32_t lim_w, uint32_t lim_h)
{
	struct xb_plane_box out = {0, 0, 0, 0};
	if (xb_plane_box_empty(b)) {
		return out;
	}
	int32_t x0 = b->x < 0 ? 0 : b->x;
	int32_t y0 = b->y < 0 ? 0 : b->y;
	int32_t x1 = b->x + (int32_t)b->w;
	int32_t y1 = b->y + (int32_t)b->h;
	if (x1 > (int32_t)lim_w) {
		x1 = (int32_t)lim_w;
	}
	if (y1 > (int32_t)lim_h) {
		y1 = (int32_t)lim_h;
	}
	if (x1 <= x0 || y1 <= y0) {
		return out;
	}
	out.x = x0;
	out.y = y0;
	out.w = (uint32_t)(x1 - x0);
	out.h = (uint32_t)(y1 - y0);
	return out;
}

/*!
 * Grow @p b out to a 4-pixel grid, then clamp into [0, @p lim_w) x [0, @p lim_h).
 *
 * The snap is deliberate: `CopyTextureRegion` on a COPY queue is only documented
 * as offset-free for uncompressed formats, and a mis-copied plane shows up as a
 * subtly torn 2D band rather than a hard failure — the kind of defect that costs
 * a day. Four pixels is free (the box is already hundreds wide) and covers every
 * block size a copy queue could impose.
 *
 * The clamp AFTER it is what #918 review F5/F6 is about: the snap can push the
 * box past a source that is not a multiple of 4 (an authored mask is created at
 * the app's own dims), and an over-range box is not an error the caller sees —
 * the copy is silently DROPPED, leaving whatever the destination held.
 */
static inline struct xb_plane_box
xb_plane_box_snap_clamp(const struct xb_plane_box *b, uint32_t lim_w, uint32_t lim_h)
{
	struct xb_plane_box snapped = {0, 0, 0, 0};
	if (xb_plane_box_empty(b)) {
		return snapped;
	}
	const int32_t x0 = b->x & ~3;
	const int32_t y0 = b->y & ~3;
	const int32_t x1 = (b->x + (int32_t)b->w + 3) & ~3;
	const int32_t y1 = (b->y + (int32_t)b->h + 3) & ~3;
	snapped.x = x0;
	snapped.y = y0;
	snapped.w = (uint32_t)(x1 - x0);
	snapped.h = (uint32_t)(y1 - y0);
	return xb_plane_box_clamp(&snapped, lim_w, lim_h);
}

/*!
 * The transportable extent of a plane: min(source, allocation) per axis, with a
 * source extent of 0 meaning "not known yet, use the allocation".
 *
 * One expression, called from both the stage clamp and the record clamp. They
 * used to disagree — one clamped to the panel, one to min(source, panel) — which
 * is how #918 review F5's uninitialised band survived a fix aimed at F6.
 */
static inline void
xb_plane_limits(uint32_t src_w, uint32_t src_h, uint32_t alloc_w, uint32_t alloc_h, uint32_t *out_w, uint32_t *out_h)
{
	*out_w = (src_w != 0 && src_w < alloc_w) ? src_w : alloc_w;
	*out_h = (src_h != 0 && src_h < alloc_h) ? src_h : alloc_h;
}

/*!
 * What this frame's submit should do with a plane whose write slot holds
 * generation @p slot_seq and still OWES @p owed, given that the frame staged
 * generation @p stage_seq over @p staged.
 *
 * @p owed is what the slot accumulated across the frames it was not the write
 * slot; @p staged is this frame's own dirty box. They are separate parameters
 * because the ORDER is load-bearing — the change-skip asks whether the slot owes
 * anything BEFORE this frame's box is folded in. Fold first and every slot that
 * already holds the current generation looks dirty, which turns the skip into a
 * copy on every frame and inverts the entire bandwidth argument.
 *
 * @param half_rate,parity The bandwidth gate's latch: a latched plane transports
 *        on every other seq.
 */
static inline enum xb_plane_action
xb_plane_decide(uint64_t slot_seq,
                uint64_t stage_seq,
                const struct xb_plane_box *owed,
                const struct xb_plane_box *staged,
                bool half_rate,
                uint64_t seq,
                uint64_t parity)
{
	/*
	 * The slot already carries exactly this generation AND owes no accumulated
	 * box, so there is nothing to transport. The consume half keeps sampling the
	 * pixels already there — which is why the recipe carries plane_seq: a
	 * change-skipped plane is provably the SAME content, never merely an old one.
	 */
	if (slot_seq == stage_seq && xb_plane_box_empty(owed)) {
		return XB_PLANE_SKIP_UNCHANGED;
	}
	if (half_rate && (seq & 1ull) != parity) {
		return XB_PLANE_SKIP_HALF_RATE;
	}
	if (xb_plane_box_empty(owed) && xb_plane_box_empty(staged)) {
		return XB_PLANE_SKIP_EMPTY;
	}
	return XB_PLANE_COPY;
}

/*!
 * #918 review F3 — whether a slot may be stamped VALID in the composite recipe.
 *
 * The test is "these pixels ARE the generation the frame staged", not "this slot
 * has some pixels". A change-skip satisfies it by construction, which is exactly
 * what a change-skip proves. A half-rate or empty-box skip does not: those leave
 * the slot on an older generation, and stamping them valid is what let a stale 2D
 * band composite under a current frame with nothing anywhere able to tell.
 */
static inline bool
xb_plane_slot_is_valid(bool live, bool staged, uint64_t slot_seq, uint64_t stage_seq)
{
	return live && staged && slot_seq != 0 && slot_seq == stage_seq;
}

/*!
 * The #918 bandwidth gate's per-second verdict (rates in bytes per second).
 */
enum xb_gate_action
{
	//! Nothing to do this window.
	XB_GATE_NONE,
	//! A latched plane may go back to full rate once this holds for the un-latch
	//! dwell: the release clock runs.
	XB_GATE_SETTLED,
	//! Over budget and the planes are a real share of it: latch the worst plane.
	XB_GATE_LATCH,
	//! Over budget, but the atlas is the cost and a plane's rate is no lever.
	XB_GATE_ATLAS_ONLY,
};

/*!
 * The gate's decision, extracted so the rule can be tested without a bridge.
 *
 * The release test is the one that was wrong. It used to be "the TOTAL is back
 * under the gate", which an atlas that alone exceeds the gate (8K stereo is
 * ~3.1 GB/s at 60 Hz) can never satisfy — the latch then held for the whole
 * session, and since a latched plane's own traffic dropped under the floor the
 * moment the UI went idle, nothing could ever release it either. Now a latched
 * plane is released when EITHER
 *  - the transport would fit at FULL plane rate (a latched plane carries about
 *    half its traffic, so full rate is roughly total + plane_rate), or
 *  - the planes have gone idle (under half the floor): halving an idle plane
 *    saves nothing, and it is the next burst that must be at full rate.
 */
static inline enum xb_gate_action
xb_gate_decide(uint64_t total_rate, uint64_t plane_rate, bool any_latched, uint64_t gate, uint64_t floor)
{
	if (any_latched) {
		const bool would_fit = total_rate + plane_rate <= gate;
		const bool idle = plane_rate * 2 < floor;
		if (would_fit || idle) {
			return XB_GATE_SETTLED;
		}
	}
	if (total_rate <= gate) {
		return XB_GATE_NONE;
	}
	if (plane_rate < floor) {
		return XB_GATE_ATLAS_ONLY;
	}
	return XB_GATE_LATCH;
}

/*!
 * Whether a slot's plane may be COMPOSITED: valid (it holds exactly the staged
 * generation), or — on a half-rate plane — it holds the NEWEST generation ever
 * transported (`slot_copy_n == newest_copy_n`, which a catch-up establishes).
 *
 * Without the second clause every half-rate skip stamped the plane invalid, the
 * consume half bailed the composite, and that frame went out with no 2D at all:
 * panels and UI blinked at half the frame rate, and a vendor weaver keyed to the
 * 2D regions blinked with them. A newest-transported plane is one frame behind
 * the 3D at most — the documented cost of half rate — and is coherent pixels of
 * a single generation, so compositing it is the honest picture, not a stale one.
 */
static inline bool
xb_plane_slot_is_presentable(bool live,
                             bool staged,
                             uint64_t slot_seq,
                             uint64_t stage_seq,
                             bool half_rate,
                             uint64_t slot_copy_n,
                             uint64_t newest_copy_n)
{
	if (xb_plane_slot_is_valid(live, staged, slot_seq, stage_seq)) {
		return true;
	}
	return half_rate && live && staged && slot_seq != 0 && slot_copy_n != 0 && slot_copy_n == newest_copy_n;
}

/*!
 * Which slot a HALF-RATE skip catches up from, on the output device alone.
 *
 * A half-rate skip used to leave the write slot holding whatever it was last
 * given — with a ring of 3 and a copy every other seq, that is the content of
 * three frames ago, while the slot before it carries one frame ago. The consume
 * half composites whatever the slot holds (its recipe's plane_seq matches the
 * slot, so the stale-plane test passes), so the visible 2D band ran
 * 0, -2, 2, 0, 4, 2, ...: a progress bar or a cursor stepping BACK in time on
 * every skipped frame, not merely updating at half rate.
 *
 * The gate exists to save the cross-adapter hop. A slot-to-slot copy between two
 * egress textures never crosses it, so a skip can still be made to show the
 * newest transported content. This returns the slot holding it: the one with
 * the highest @p slot_copy_n (a per-plane monotonic transport counter; content
 * seqs are hashes and cannot be ordered), provided it is strictly newer than
 * @p eg itself and has ever been written. -1 means nothing to catch up from.
 */
static inline int
xb_plane_catchup_source(const uint64_t *slot_seq, const uint64_t *slot_copy_n, int ring, int eg)
{
	int best = -1;
	uint64_t best_n = slot_copy_n[eg];
	for (int i = 0; i < ring; i++) {
		if (i != eg && slot_seq[i] != 0 && slot_copy_n[i] > best_n) {
			best = i;
			best_n = slot_copy_n[i];
		}
	}
	return best;
}


/*
 *
 * Pixel-true damage (DXR_XB_PLANE_DAMAGE).
 *
 * The caller's content seq is a hash of swapchain image indices and layer rects,
 * never of pixels, and its box is the union of the layer rects. An app that
 * re-acquires and redraws an identical full-window UI layer every frame therefore
 * looks like a full-window change on every frame: 33 MB per hop per frame at 4K.
 * The bridge compares the new source with a producer-local reference of the last
 * accepted generation, tile by tile, and resolves the change from that instead.
 * The rules below are what it does with the answer.
 *
 */

//! Edge of one damage tile, in plane pixels. The compare shader's group covers
//! exactly one tile, so the two must agree.
#define XB_DAMAGE_TILE 32u

//! Tiles needed to cover @p extent pixels along one axis.
static inline uint32_t
xb_damage_tiles(uint32_t extent)
{
	return (extent + XB_DAMAGE_TILE - 1u) / XB_DAMAGE_TILE;
}

//! How a staged content change was resolved.
enum xb_plane_change_outcome
{
	/*!
	 * No pixel answer (no reference, probe unavailable, timed out or failed):
	 * exactly the pre-probe rule, every slot owes the old box plus the caller's.
	 */
	XB_CHANGE_FALLBACK,
	//! The new generation is pixel-identical to the previous one: relabel.
	XB_CHANGE_IDENTICAL,
	//! Some tiles differ: every slot owes their bounding box, nothing else.
	XB_CHANGE_DAMAGED,
};

/*!
 * Whether a content change may be answered by the pixel probe.
 *
 * The reference must hold exactly the previous generation (@p ref_seq ==
 * @p prev_seq) over exactly the extent the probe will compare (@p ref_w x
 * @p ref_h == the plane's transportable extent): a reference filled before a
 * resize, a re-bind or an invalidate describes other pixels, and comparing
 * against it would declare damage, or worse identity, about pixels it never
 * held. A same-adapter bridge has no link to save, so it never probes.
 */
static inline bool
xb_plane_probe_eligible(bool enabled,
                        bool same_adapter,
                        bool staged,
                        bool ref_valid,
                        uint64_t ref_seq,
                        uint64_t prev_seq,
                        uint64_t new_seq,
                        uint32_t ref_w,
                        uint32_t ref_h,
                        uint32_t lim_w,
                        uint32_t lim_h)
{
	return enabled && !same_adapter && staged && ref_valid && prev_seq != 0 && new_seq != 0 &&
	       new_seq != prev_seq && ref_seq == prev_seq && lim_w != 0 && lim_h != 0 && ref_w == lim_w &&
	       ref_h == lim_h;
}

/*!
 * The damage box from the probe's per-tile flags: the bounding box of every
 * tile whose flag is non-zero, clamped to the transportable extent
 * @p lim_w x @p lim_h. Empty when no tile differs.
 *
 * @p flags is row-major, @p tiles_x per row, and must cover
 * `xb_damage_tiles(lim_w) x xb_damage_tiles(lim_h)` tiles. One box rather than a
 * list because the slots owe one box each (F4's accumulator); a top bar plus a
 * bottom dock that both change still gives the whole window, which is today's
 * cost, never more.
 */
static inline struct xb_plane_box
xb_plane_damage_from_tiles(const uint32_t *flags, uint32_t tiles_x, uint32_t lim_w, uint32_t lim_h)
{
	struct xb_plane_box out = {0, 0, 0, 0};
	if (flags == 0 || tiles_x == 0 || lim_w == 0 || lim_h == 0) {
		return out;
	}
	const uint32_t tx = xb_damage_tiles(lim_w);
	const uint32_t ty = xb_damage_tiles(lim_h);
	const uint32_t nx = tx < tiles_x ? tx : tiles_x;
	uint32_t x0 = UINT32_MAX, y0 = UINT32_MAX, x1 = 0, y1 = 0;
	bool any = false;
	for (uint32_t y = 0; y < ty; y++) {
		for (uint32_t x = 0; x < nx; x++) {
			if (flags[y * tiles_x + x] != 0) {
				any = true;
				x0 = x < x0 ? x : x0;
				y0 = y < y0 ? y : y0;
				x1 = x + 1 > x1 ? x + 1 : x1;
				y1 = y + 1 > y1 ? y + 1 : y1;
			}
		}
	}
	if (!any) {
		return out;
	}
	const struct xb_plane_box raw = {(int32_t)(x0 * XB_DAMAGE_TILE), (int32_t)(y0 * XB_DAMAGE_TILE),
	                                 (x1 - x0) * XB_DAMAGE_TILE, (y1 - y0) * XB_DAMAGE_TILE};
	return xb_plane_box_clamp(&raw, lim_w, lim_h);
}

/*!
 * What a resolved content change does to the plane's boxes.
 *
 * @param last The box the previous generation's content occupied (the caller's).
 * @param caller The caller's box for the new generation.
 * @param damage The probe's damage box (DAMAGED only).
 * @param prev_staged The staged box before this change.
 * @param cur_staged The staged box the caller set with this change.
 * @param[out] owe_add What EVERY slot's owed box grows by.
 * @param[out] staged The staged box the submit folds into the write slot.
 * @param[out] new_last What the plane records as the content's box.
 *
 * - FALLBACK is the F4 rule unchanged: owe `last ∪ caller`, stage the caller's.
 * - DAMAGED owes the damage ONLY, and that is not a weakening of F4: the probe
 *   compared the whole transportable extent, so pixels the content vacated are
 *   in the damage like any other changed pixel. `last` stays the CALLER's box,
 *   so a later frame that falls back is still covered.
 * - IDENTICAL owes nothing and keeps the previous staged box (the slots that
 *   are behind still owe what they owed; a stage box is folded only into a slot
 *   being copied anyway). `last` grows to cover both boxes, because the same
 *   pixels were described by both.
 */
static inline void
xb_plane_resolve_change(enum xb_plane_change_outcome o,
                        const struct xb_plane_box *last,
                        const struct xb_plane_box *caller,
                        const struct xb_plane_box *damage,
                        const struct xb_plane_box *prev_staged,
                        const struct xb_plane_box *cur_staged,
                        struct xb_plane_box *owe_add,
                        struct xb_plane_box *staged,
                        struct xb_plane_box *new_last)
{
	const struct xb_plane_box empty = {0, 0, 0, 0};
	switch (o) {
	case XB_CHANGE_IDENTICAL:
		*owe_add = empty;
		*staged = *prev_staged;
		*new_last = *last;
		xb_plane_box_union(new_last, caller);
		return;
	case XB_CHANGE_DAMAGED:
		*owe_add = *damage;
		*staged = *damage;
		*new_last = *caller;
		return;
	case XB_CHANGE_FALLBACK:
	default:
		*owe_add = *last;
		xb_plane_box_union(owe_add, caller);
		*staged = *cur_staged;
		*new_last = *caller;
		return;
	}
}

/*!
 * IDENTICAL — relabel every slot that holds exactly the previous generation
 * @p prev_seq with @p new_seq. Its pixels ARE the new generation; what it owes,
 * if anything, it still owes. A slot on any other generation is left alone: its
 * pixels are not the previous generation's, so they are not the new one's
 * either, and its owed box already covers the difference.
 *
 * @p slot_prev_seq receives the label each relabelled slot had, so a reader
 * that took the slot's recipe just before the relabel still finds the pixels it
 * asked for (@ref xb_plane_slot_holds). The alias is stored FIRST, then a
 * release fence, then the new label, so a reader that loads the label and then
 * (after an acquire fence) the alias, as @ref xb_plane_slot_holds_at does, can
 * never see the new label without its alias.
 *
 * @return a bit per relabelled slot.
 */
static inline uint32_t
xb_plane_relabel_slots(uint64_t *slot_seq, uint64_t *slot_prev_seq, int ring, uint64_t prev_seq, uint64_t new_seq)
{
	uint32_t mask = 0;
	if (prev_seq == 0 || new_seq == 0 || prev_seq == new_seq) {
		return 0;
	}
	for (int i = 0; i < ring; i++) {
		if (slot_seq[i] == prev_seq) {
			slot_prev_seq[i] = prev_seq;
			XB_PLANE_RELEASE_FENCE();
			slot_seq[i] = new_seq;
			mask |= 1u << (uint32_t)i;
		}
	}
	return mask;
}

/*!
 * #918 review F3 with relabelling — whether a slot holds the pixels a reader's
 * recipe asked for. @p want_seq 0 skips the test. Otherwise the slot must carry
 * @p want_seq, or carry it as the label it had before its latest relabel (the
 * same pixels, proven by the probe). A slot that was COPIED into since has its
 * @p slot_prev_seq cleared, so a stale recipe is still refused.
 */
static inline bool
xb_plane_slot_holds(uint64_t slot_seq, uint64_t slot_prev_seq, uint64_t want_seq)
{
	if (slot_seq == 0) {
		return false;
	}
	return want_seq == 0 || want_seq == slot_seq || (slot_prev_seq != 0 && want_seq == slot_prev_seq);
}

/*!
 * @ref xb_plane_slot_holds for slot @p slot, read the way another thread must
 * read the labels: the label first, an acquire fence, then the alias (the
 * mirror of @ref xb_plane_relabel_slots' store order).
 */
static inline bool
xb_plane_slot_holds_at(const uint64_t *slot_seq, const uint64_t *slot_prev_seq, int slot, uint64_t want_seq)
{
	const uint64_t label = slot_seq[slot];
	XB_PLANE_ACQUIRE_FENCE();
	const uint64_t alias = slot_prev_seq[slot];
	return xb_plane_slot_holds(label, alias, want_seq);
}

/*
 *
 * Damage-probe back-off: a plane whose probes keep timing out (the app's GPU
 * runs more than the CPU wait behind) stops probing for a while.
 *
 */

//! Consecutive probe timeouts on one plane that suspend its probing.
#define XB_DAMAGE_SUSPEND_AFTER_TIMEOUTS 4u
//! Frames (submits) the first suspension lasts: 2 s at 60 Hz.
#define XB_DAMAGE_SUSPEND_FRAMES 120u
//! Each further suspension doubles, up to this (about 32 s at 60 Hz).
#define XB_DAMAGE_SUSPEND_FRAMES_MAX 1920u
//! Consecutive answered probes after which the suspension length starts over.
#define XB_DAMAGE_SUSPEND_RESET_PROBES 600u

/*!
 * Per-plane back-off state. Zero-initialised = probing, no history.
 *
 * Every timed-out probe costs the CPU wait AND a full-extent reference refill
 * (no answer, so the next change has to be probed against fresh pixels), which
 * is worse than not probing at all (`DXR_XB_PLANE_DAMAGE=0`). So after
 * @ref XB_DAMAGE_SUSPEND_AFTER_TIMEOUTS consecutive timeouts the plane is
 * suspended for @ref XB_DAMAGE_SUSPEND_FRAMES frames, doubling per suspension
 * up to @ref XB_DAMAGE_SUSPEND_FRAMES_MAX; while suspended the plane takes the
 * kill-switch path exactly (no probe, no pending change, no reference refill).
 * The length starts over only after @ref XB_DAMAGE_SUSPEND_RESET_PROBES answered
 * probes in a row, so a GPU that is late every few seconds is not re-probed at
 * the base rate.
 */
struct xb_probe_backoff
{
	//! Consecutive timed-out probes.
	uint32_t timeouts;
	//! Frames of suspension left (0 = probing).
	uint32_t suspend_left;
	//! Length of the next suspension (0 = XB_DAMAGE_SUSPEND_FRAMES).
	uint32_t next_suspend;
	//! Consecutive answered probes (saturates).
	uint32_t ok_run;
	//! Suspended at least once and no probe answered since.
	bool awaiting_resume;
};

enum xb_probe_backoff_event
{
	XB_PROBE_BACKOFF_NONE = 0,
	//! This timeout suspended the plane's probing (warn once).
	XB_PROBE_BACKOFF_SUSPENDED,
	//! The first answered probe after a suspension (warn once).
	XB_PROBE_BACKOFF_RESUMED,
};

//! The plane must not probe this frame: take the kill-switch path.
static inline bool
xb_probe_backoff_suspended(const struct xb_probe_backoff *b)
{
	return b->suspend_left > 0;
}

//! Once per frame (submit), per plane: count a suspension down.
static inline void
xb_probe_backoff_tick(struct xb_probe_backoff *b)
{
	if (b->suspend_left > 0) {
		b->suspend_left--;
	}
}

//! Report one probe of the plane: answered, or timed out.
static inline enum xb_probe_backoff_event
xb_probe_backoff_result(struct xb_probe_backoff *b, bool timed_out)
{
	if (!timed_out) {
		b->timeouts = 0;
		if (b->ok_run < XB_DAMAGE_SUSPEND_RESET_PROBES) {
			b->ok_run++;
		}
		if (b->ok_run >= XB_DAMAGE_SUSPEND_RESET_PROBES) {
			b->next_suspend = 0;
		}
		if (b->awaiting_resume) {
			b->awaiting_resume = false;
			return XB_PROBE_BACKOFF_RESUMED;
		}
		return XB_PROBE_BACKOFF_NONE;
	}
	b->ok_run = 0;
	if (++b->timeouts < XB_DAMAGE_SUSPEND_AFTER_TIMEOUTS) {
		return XB_PROBE_BACKOFF_NONE;
	}
	const uint32_t len = b->next_suspend != 0 ? b->next_suspend : XB_DAMAGE_SUSPEND_FRAMES;
	b->suspend_left = len;
	b->next_suspend = len >= XB_DAMAGE_SUSPEND_FRAMES_MAX / 2u ? XB_DAMAGE_SUSPEND_FRAMES_MAX : len * 2u;
	b->timeouts = 0;
	b->awaiting_resume = true;
	return XB_PROBE_BACKOFF_SUSPENDED;
}

#ifdef __cplusplus
}
#endif
