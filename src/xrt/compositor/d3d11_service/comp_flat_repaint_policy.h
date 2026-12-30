// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  When an app window that does not hold the panel is repainted flat while
 *         the output-device split is active, and how long the resources for it
 *         live: pure, and therefore testable (#3200).
 * @ingroup comp_d3d11_service
 *
 * Under the split the window's atlas is on the render adapter and its back buffer
 * on the output adapter, so its picture has to cross first. That takes two steps
 * on two render ticks, and neither waits: SUBMIT view 0 to the window's own
 * bridge, and later PRESENT the copy that has landed.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * Least time between two submits of one window: about 30 a second. A little under
 * two 60 Hz periods, so that jitter does not turn every second tick into every third.
 */
#define COMP_FLAT_REPAINT_INTERVAL_NS (30LL * 1000000LL)

/*!
 * A submit that has not landed after this long never will: the bridge skips a
 * frame without saying so when its GPU side cannot take it.
 */
#define COMP_FLAT_REPAINT_LOST_NS (500LL * 1000000LL)

//! The render thread has stopped asking for the window (it took the panel, a
//! workspace is composed, it moved to the render adapter): its stream goes.
#define COMP_FLAT_STREAM_UNWANTED_NS (2000LL * 1000000LL)

//! The window cannot be seen: its stream goes after this long.
#define COMP_FLAT_STREAM_HIDDEN_NS (5000LL * 1000000LL)

//! What to do for one window on one render tick.
enum comp_flat_repaint_action
{
	COMP_FLAT_REPAINT_NONE = 0,
	COMP_FLAT_REPAINT_SUBMIT,  //!< Send view 0 across.
	COMP_FLAT_REPAINT_PRESENT, //!< Show the newest copy that has landed.
};

/*!
 * One window that does not hold the panel, on one render tick.
 */
struct comp_flat_repaint_state
{
	//! No pixel of the window can be seen.
	bool hidden;
	//! View 0 fits the window's stream (one that does not is being replaced).
	bool fits;
	//! The back buffer is not the one last presented to (new chain, new size).
	bool target_changed;
	//! How often the client has painted its atlas.
	uint32_t paint_seq;
	//! @ref paint_seq when view 0 was last submitted.
	uint32_t submitted_paint_seq;
	/*!
	 * The first submit since the window lost the panel, 0 = none yet. A window
	 * that never held it starts at 0 too. An older copy is never shown.
	 */
	uint64_t first_seq;
	uint64_t submitted_seq; //!< Newest submit, 0 = none.
	uint64_t landed_seq;    //!< Newest submit whose copy has finished, 0 = none.
	uint64_t presented_seq; //!< The submit on the window now, 0 = none (or a woven frame).
	int64_t last_submit_ns; //!< When @ref submitted_seq was sent.
};

/*!
 * The step this window takes now.
 *
 * A landed copy goes first, whatever its age, so that a window whose presents are
 * held back catches up by one frame and never queues more. One submit is in
 * flight at a time.
 */
static inline enum comp_flat_repaint_action
comp_flat_repaint_decide(const struct comp_flat_repaint_state *s, int64_t now_ns)
{
	if (s->hidden) {
		return COMP_FLAT_REPAINT_NONE;
	}
	if (s->first_seq != 0 && s->landed_seq >= s->first_seq &&
	    (s->landed_seq > s->presented_seq || s->target_changed)) {
		return COMP_FLAT_REPAINT_PRESENT;
	}
	if (!s->fits) {
		return COMP_FLAT_REPAINT_NONE;
	}
	const int64_t age_ns = now_ns - s->last_submit_ns;
	const bool in_flight = s->submitted_seq > s->landed_seq;
	if (in_flight && age_ns < COMP_FLAT_REPAINT_LOST_NS) {
		return COMP_FLAT_REPAINT_NONE;
	}
	if (s->submitted_seq != 0 && age_ns < COMP_FLAT_REPAINT_INTERVAL_NS) {
		return COMP_FLAT_REPAINT_NONE;
	}
	// Nothing new to show, and what was sent did arrive.
	if (s->first_seq != 0 && !in_flight && s->paint_seq == s->submitted_paint_seq) {
		return COMP_FLAT_REPAINT_NONE;
	}
	return COMP_FLAT_REPAINT_SUBMIT;
}

//! What to do with one window's stream (its bridge and its scaler).
enum comp_flat_stream_action
{
	COMP_FLAT_STREAM_KEEP = 0, //!< Leave things as they are, stream or none.
	COMP_FLAT_STREAM_BUILD,    //!< Make one, or a larger one in place of this one.
	COMP_FLAT_STREAM_DROP,
};

/*!
 * One window's stream, on one commit of its client.
 */
struct comp_flat_stream_state
{
	bool have;                   //!< There is a stream.
	bool fits;                   //!< View 0 fits it.
	int64_t wanted_ns;           //!< When the render thread last asked for one, 0 = never.
	int64_t hidden_since_ns;     //!< Since when the window cannot be seen, 0 = it can.
	int64_t build_not_before_ns; //!< Pause after the last build.
};

//! Has the render thread asked for this window's stream lately?
static inline bool
comp_flat_stream_wanted(int64_t wanted_ns, int64_t now_ns)
{
	return wanted_ns != 0 && now_ns - wanted_ns < COMP_FLAT_STREAM_UNWANTED_NS;
}

/*!
 * Make, keep or drop the window's stream.
 */
static inline enum comp_flat_stream_action
comp_flat_stream_decide(const struct comp_flat_stream_state *s, int64_t now_ns)
{
	if (!comp_flat_stream_wanted(s->wanted_ns, now_ns)) {
		return s->have ? COMP_FLAT_STREAM_DROP : COMP_FLAT_STREAM_KEEP;
	}
	if (s->hidden_since_ns != 0) {
		const bool long_hidden = now_ns - s->hidden_since_ns >= COMP_FLAT_STREAM_HIDDEN_NS;
		return s->have && long_hidden ? COMP_FLAT_STREAM_DROP : COMP_FLAT_STREAM_KEEP;
	}
	if ((s->have && s->fits) || now_ns < s->build_not_before_ns) {
		return COMP_FLAT_STREAM_KEEP;
	}
	return COMP_FLAT_STREAM_BUILD;
}

#ifdef __cplusplus
}
#endif
