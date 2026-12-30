// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Guided capture for the mirror pattern camera calibration: which
 *         camera picture becomes a view, and what to ask the person next.
 *
 * It is given the markers found in every picture (m_mirror_marker.h) and
 *
 *   - refuses a picture that cannot be used, with the reason;
 *   - measures the mirror's real tilt and distance, which people always
 *     overestimate, from the picture itself;
 *   - when the mirror is in a new place, waits a short moment and takes the
 *     sharpest, stillest picture of it (a hand cannot hold a mirror perfectly
 *     still, so there is no "do not move for n frames" rule);
 *   - says which tilt or distance is still missing, until the set satisfies
 *     the gates m_mirror_pose.h puts on a set.
 *
 * The tilt is measured under an assumed focal length and camera place. That is
 * good enough to guide; the solver decides.
 *
 * Pure C11: no clock, no camera, no allocation.
 *
 * @ingroup aux_math
 */

#pragma once

#include "math/m_mirror_marker.h"
#include "math/m_mirror_pose.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! What the last picture was worth.
enum m_mirror_guide_state
{
	M_MIRROR_GUIDE_NO_MARKERS = 0, //!< Nothing seen
	M_MIRROR_GUIDE_DIRECT,         //!< Markers seen directly: not a mirror
	M_MIRROR_GUIDE_DUPLICATE,      //!< The same marker twice: a second reflection
	M_MIRROR_GUIDE_FEW_MARKERS,    //!< Too few markers, or they cover too little of the picture
	M_MIRROR_GUIDE_TOO_BRIGHT,     //!< The markers are washed out
	M_MIRROR_GUIDE_TOO_FAR,        //!< The markers are too small in the picture
	M_MIRROR_GUIDE_MOVING,
	M_MIRROR_GUIDE_BLURRED,
	M_MIRROR_GUIDE_REPEAT,   //!< Like a view already taken
	M_MIRROR_GUIDE_UNWANTED, //!< Usable, but enough of this kind: the wanted one is still missing
	M_MIRROR_GUIDE_HOLD,     //!< Good: choosing the sharpest picture
	M_MIRROR_GUIDE_ACCEPTED, //!< A view was just taken
	M_MIRROR_GUIDE_STATE_COUNT,
};

//! What to ask for. "Edge" is the mirror's edge as the person holding it sees it.
enum m_mirror_guide_want
{
	M_MIRROR_GUIDE_WANT_SQUARE = 0, //!< Flat toward the screen
	M_MIRROR_GUIDE_WANT_TOP,        //!< Top edge toward the screen
	M_MIRROR_GUIDE_WANT_LEFT,
	M_MIRROR_GUIDE_WANT_RIGHT,
	M_MIRROR_GUIDE_WANT_TOP_LEFT,
	M_MIRROR_GUIDE_WANT_TOP_RIGHT,
	M_MIRROR_GUIDE_WANT_BOTTOM,
	M_MIRROR_GUIDE_WANT_BOTTOM_LEFT,
	M_MIRROR_GUIDE_WANT_BOTTOM_RIGHT,
	M_MIRROR_GUIDE_WANT_COUNT,
};

struct m_mirror_guide_config
{
	int image_width, image_height;
	int marker_count;
	struct m_mirror_pose_marker pattern[M_MIRROR_MARKER_COUNT]; //!< Id = index
	double focal_px;    //!< Assumed focal length; see @ref m_mirror_guide_set_focal
	double camera_m[2]; //!< Assumed place of the camera on the display plane

	// Per picture. Pixel values are for a picture 640 wide and scale with it.
	int min_markers;        //!< 6
	double min_coverage;    //!< 0.17 of the picture's width and of its height
	double min_cell_px;     //!< 6 real pixels: the detector's stated limit
	double max_motion_px;   //!< 1.2 per 1/30 s (at 640): what a rolling shutter skews
	double min_sharpness;   //!< 0.12, less in pictures wider than 1280
	double max_bright;      //!< 250
	int64_t window_ns;      //!< 400 ms: choose among this much (twice that for a view nobody asked for)
	double repeat_deg;      //!< 6: mirror turned less than this ...
	double repeat_distance; //!< 0.18: ... and moved less than this share = a repeat

	// The set. A little above the solver's own gates, because the tilt here is an estimate.
	int target_views;      //!< 12
	int max_views;         //!< 24
	int per_distance;      //!< 8: most views taken near before the far ones are served
	double near_m;         //!< 0.28: the near views are no farther than this
	double tilt_deg;       //!< 11: real mirror tilt that counts
	double distance_ratio; //!< 1.5: far / near
	int64_t skip_ns;       //!< 15 s: a tilt nobody manages is skipped for the next one
};

struct m_mirror_guide_status
{
	enum m_mirror_guide_state state;
	int accepted;
	int target;
	bool done; //!< Enough views, and the set gates hold

	enum m_mirror_guide_want want;
	bool want_far;          //!< At the far distance
	double want_distance_m; //!< 0 = any comfortable distance

	// The mirror now, when it could be measured.
	bool measured;
	double tilt_deg;  //!< Real tilt of the mirror from square
	double toward[2]; //!< Which edge is nearer the screen: +x right, +y top
	double distance_m;
	double motion_px; //!< Per 1/30 s, at 640 wide
	double sharpness; //!< Of the softest marker
	double cell_px;   //!< Of the smallest marker

	// The set so far.
	int tilted_views;
	bool two_directions;
	double set_distance_ratio;
};

//! One candidate or accepted view.
struct m_mirror_guide_view
{
	struct m_mirror_pose_view view;
	int64_t capture_ns;
	double normal[3];
	double distance_m;
	double score;
};

//! Large (all views are inside): allocate it on the heap.
struct m_mirror_guide
{
	struct m_mirror_guide_config config;
	int view_count;
	struct m_mirror_guide_view views[M_MIRROR_POSE_MAX_VIEWS];

	struct m_mirror_marker_frame last; //!< For the motion
	int64_t last_ns;
	bool has_last;

	bool choosing;
	int64_t choosing_since_ns;
	struct m_mirror_guide_view best;

	int want_at; //!< Position in the order of asking
	int64_t want_since_ns;
	bool has_want;
};

/*!
 * Defaults, and the pattern of a layout on a display of @p display_px pixels
 * and @p display_m metres. The camera is assumed on the top edge.
 */
void
m_mirror_guide_config_init(struct m_mirror_guide_config *config,
                           const struct m_mirror_marker_layout *layout,
                           const int display_px[2],
                           const double display_m[2],
                           int image_width,
                           int image_height);

void
m_mirror_guide_init(struct m_mirror_guide *g, const struct m_mirror_guide_config *config);

//! The next picture's markers. Pictures come in time order.
void
m_mirror_guide_push(struct m_mirror_guide *g,
                    const struct m_mirror_marker_frame *frame,
                    int64_t capture_ns,
                    struct m_mirror_guide_status *out);

//! A better focal length (from a first solve): every view taken is measured again.
void
m_mirror_guide_set_focal(struct m_mirror_guide *g, double focal_px);

//! Ask for @p count more views (the solver was not satisfied). False when the limit is reached.
bool
m_mirror_guide_extend(struct m_mirror_guide *g, int count);

//! Copy the accepted views into a solver input (view_count and views only).
void
m_mirror_guide_fill_views(const struct m_mirror_guide *g, struct m_mirror_pose_input *input);

//! What to do next, in plain words for the screen.
const char *
m_mirror_guide_want_text(enum m_mirror_guide_want want);

//! What was wrong with the last picture (or that it was good), in plain words.
const char *
m_mirror_guide_state_text(enum m_mirror_guide_state state);

/*!
 * Mirror plane (unit normal from the camera toward the mirror, distance) from
 * one view, for a focal length and an assumed camera place. False when the
 * corners do not fix it.
 */
bool
m_mirror_guide_measure(const struct m_mirror_guide_config *config,
                       const struct m_mirror_marker_frame *frame,
                       double normal[3],
                       double *distance_m);

#ifdef __cplusplus
}
#endif
