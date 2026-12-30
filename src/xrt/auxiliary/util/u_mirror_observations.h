// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Reader and writer for the mirror pattern calibration's observation file
 *         (`displayxr-mirror-observations`, version 1): marker corners per
 *         view, never camera frames.
 *
 * Format and rules: docs/specs/runtime/tracking-provider-discovery.md section
 * 6, "Observation file". The reader refuses an unknown format or version and
 * ignores unknown keys. It **never reads the `truth` block** a simulated file
 * carries. The result feeds math/m_mirror_pose.h.
 *
 * @ingroup aux_util
 */

#pragma once

#include "math/m_mirror_pose.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define U_MIRROR_OBSERVATIONS_FORMAT "displayxr-mirror-observations"
#define U_MIRROR_OBSERVATIONS_VERSION 1
#define U_MIRROR_OBSERVATIONS_KEY_MAX 128

//! One parsed file. Large (it holds the solver's input): allocate it on the heap.
struct u_mirror_observations
{
	char camera_key[U_MIRROR_OBSERVATIONS_KEY_MAX];
	char screen[U_MIRROR_OBSERVATIONS_KEY_MAX];
	char setup[16];       //!< "hand-mirror" or "wall-mirror"
	char size_source[16]; //!< "reported" or "ruler"
	bool synthetic;

	// The display, as used for the pattern.
	int pixel_width, pixel_height;
	double width_m, height_m;

	// The stream mode the intrinsics belong to.
	int stream_width, stream_height;
	char mode[64];
	bool has_crop;
	int crop[4]; //!< x, y, w, h in sensor pixels

	// The ruler check: the size one marker should measure, and what the user measured.
	int ruler_marker_id;      //!< The file's choice, else the first marker
	double ruler_expected_mm; //!< From the pattern and the display size as read (not the file's own number)
	bool has_ruler_measured;
	double ruler_measured_mm;

	struct m_mirror_pose_input input;
};

/*!
 * Parse @p json_text. False with a reason in @p why on anything the spec
 * refuses: wrong format or version, a missing or mistyped key, a pattern
 * marker wound the wrong way, a view in another stream mode, an unknown or
 * repeated marker id, more views or markers than the solver takes.
 */
bool
u_mirror_observations_parse(const char *json_text, struct u_mirror_observations *out, char *why, size_t why_size);

/*!
 * The file text for @p obs: what @ref u_mirror_observations_parse reads back.
 * Everything comes from @p obs, the pattern and the views from its `input`
 * (the ruler check names `ruler_marker_id`; its expected size is worked out
 * from the pattern). @p capture_ns holds one time per view, or NULL;
 * @p line_ns is the row time, 0 = unknown; @p generator may be NULL. NULL when
 * out of memory or when the parser would refuse the result. Free with free().
 */
char *
u_mirror_observations_format(const struct u_mirror_observations *obs,
                             const int64_t *capture_ns,
                             double line_ns,
                             const char *generator);

#ifdef __cplusplus
}
#endif
