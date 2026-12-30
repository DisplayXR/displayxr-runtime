// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Rendered camera pictures of the calibration pattern in a mirror, for
 *         tests and the capture tool's --dry-run. Not shipped.
 *
 * A picture is made by following each camera ray: through a lens with more
 * terms than the solver has, into a glass plate silvered on the back, out
 * again, onto the screen. Nothing here uses the solver's or the detector's own
 * formulas. Light is added up in linear terms and only then given the usual
 * camera tone curve, blur before, noise after.
 */

#pragma once

#include "math/m_mirror_guide.h"
#include "math/m_mirror_marker.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mirror_render_scene
{
	// Camera.
	int width, height;
	double fx, fy, cx, cy;
	double k[3], p[2]; //!< Brown-Conrady
	double r[9];       //!< Camera -> display, row-major
	double t_m[3];

	// Mirror, camera frame: n . p = d is the front of the glass.
	bool no_mirror; //!< The camera looks straight at the screen
	double n[3];
	double d_m;
	double glass_m, glass_index;
	double centre_m[2], half_m[2]; //!< The mirror's middle (x, y on its plane)
	                               //!< and half size; 0 = endless
	double line_s;                 //!< Row time of a rolling shutter; 0 = all rows at once
	double turn_dps[2];            //!< The mirror turning during the picture, degrees per
	                               //!< second about x, y

	// Screen.
	int screen_px[2];
	double screen_m[2];
	const struct m_mirror_marker_layout *layout;
	double marker_level; //!< Linear light of a marker, 0 .. 1
	double black_level;  //!< Of the black background (glow, reflections)
	double room_level;   //!< Of everything that is not the screen
	double shade[2];     //!< Uneven light: factor falls by this much across the
	                     //!< picture, x and y

	// Picture.
	double blur_px;     //!< Sigma of the lens blur
	double noise;       //!< Sigma, in levels of 0 .. 255
	bool linear_output; //!< No tone curve
	uint32_t seed;
	int cover_count; //!< Things in front of the mirror: rectangles in the
	                 //!< picture, x0 y0 x1 y1
	double cover[4][4];
	double cover_level;
};

//! A made-up laptop screen, camera and square-on mirror. No value is a
//! measurement. No layout set.
void
mirror_render_scene_init(struct mirror_render_scene *s);

//! R = Rz(roll) Ry(yaw) Rx(pitch), row-major.
void
mirror_render_rotation(double pitch_deg, double yaw_deg, double roll_deg, double r[9]);

//! Point the mirror: turned from square-on by ax about the camera's x axis,
//! then ay about y; distance along +z.
void
mirror_render_set_mirror(struct mirror_render_scene *s, double ax_deg, double ay_deg, double distance_m);

//! Render into @p out (width * height). False when out of memory.
bool
mirror_render(const struct mirror_render_scene *s, uint8_t *out);

/*!
 * Where the camera sees the screen point (@p px, @p py) (display pixels), found
 * by searching with the same rays. False when it is not in the picture.
 */
bool
mirror_render_locate(const struct mirror_render_scene *s, double px, double py, double uv[2]);

/*!
 * A person holding the mirror and following the guidance, for a run without a
 * camera: takes time to move, tilts less than asked at first, trembles.
 */
struct mirror_render_person
{
	double turn_deg[2]; //!< About the camera's x and y axes
	double distance_m;
	double shown_deg[2]; //!< Turn with the tremor, as last put in the scene
	double time_s;
	double asked_since_s;
	int asked;         //!< What the person is doing now
	double tremor_deg; //!< 0.08
	bool placed;
};

void
mirror_render_person_init(struct mirror_render_person *p);

//! Move for @p dt_s seconds toward what @p status asks (NULL = just lifting the
//! mirror) and pose the scene's mirror.
void
mirror_render_person_step(struct mirror_render_person *p,
                          const struct m_mirror_guide_status *status,
                          double dt_s,
                          struct mirror_render_scene *scene);

#ifdef __cplusplus
}
#endif
