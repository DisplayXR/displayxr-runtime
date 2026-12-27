// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  displayxr-depth-check: what lands on the glass, and how much depth
 *         there is around it, for a depth map, a stereo pair or a mesh.
 *
 * The checker for docs/guides/depth-and-convergence.md. It holds no placement
 * rule of its own for pictures: it compiles the runtime's reference code
 * (u_lift_autoconv, u_stereo_auto, u_stereo_comfort, u_conv_viewsyn,
 * conv_policy) and reports what that code decides. The object rule (§2 of the
 * guide) has no runtime implementation; dc_mesh.c is its reference.
 *
 * Conventions shared by every file here:
 *  - z_front: metres in FRONT of the glass (toward the viewer), negative behind.
 *  - disparity: on the glass, positive = BEHIND (uncrossed), as u_stereo_auto.
 *  - diopters: |1 / (V - z_front) - 1 / V|, V = the viewing distance.
 */

#pragma once

#include "util/u_stereo_comfort.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DC_VERSION 1

/*
 * Viewing geometry.
 */

struct dc_geom
{
	double width_m;  //!< the picture's / tile's width on the glass
	double height_m; //!< its height
	double viewer_m; //!< viewing distance V
	double ipd_m;    //!< eye separation
	double user_scale;
	enum u_stereo_comfort_zone zone;
	float zone_custom_diopters;
	double flat_fraction; //!< "flat" below this fraction of the zone's total disparity
	//! Metric depth at real proportions: a distant scene has little depth by
	//! design, so a small amount is reported as information and not as "flat".
	bool metric_amount;
};

void
dc_geom_default(struct dc_geom *g);

//! Signed disparity on the glass (metres, positive = behind) of a point z_front in front.
double
dc_disparity_m(const struct dc_geom *g, double z_front_m);

//! Inverse of dc_disparity_m: z_front for a signed disparity.
double
dc_z_from_disparity_m(const struct dc_geom *g, double disparity_m);

/*
 * Amount: the depth around the glass, robust (1st / 99th percentile) and extreme.
 */

struct dc_amount
{
	bool valid;
	double front_mm, behind_mm;             //!< disparity, robust
	double front_max_mm, behind_max_mm;     //!< disparity, extreme
	double front_diopters, behind_diopters; //!< robust
	double front_depth_mm, behind_depth_mm; //!< distance from the glass, robust
	double share_front;                     //!< fraction of the samples in front of the glass
	double total_mm;                        //!< front_mm + behind_mm
	//! The 5th / 95th percentile extent from the glass, metres: what the
	//! comfort ceiling judges (dc_ceiling_k).
	double front_extent_m, behind_extent_m;
};

//! The comfort zone as distances from the glass, metres, both positive
//! (behind may be +inf): the limits a converter is given.
void
dc_comfort_limits_m(const struct dc_geom *g, double *out_front_m, double *out_behind_m);

/*!
 * The comfort ceiling: the factor to scale depth by, about the glass, so that
 * the measured extent fits the zone. Never above 1 (a ceiling, not a target),
 * and 1 when nothing exceeds.
 */
double
dc_ceiling_k(const struct dc_geom *g, double front_extent_m, double behind_extent_m);

//! From positions (metres in front of the glass). Sorts @p z in place.
void
dc_amount_from_z(double *z_front_m, size_t n, const struct dc_geom *g, struct dc_amount *out);

//! From three signed disparities (metres, positive = behind): nearest, farthest, and the share in front.
void
dc_amount_from_disparity(
    double near_m, double far_m, double share_front, const struct dc_geom *g, struct dc_amount *out);

#define DC_MAX_WARNINGS 8

struct dc_verdict
{
	uint32_t count;
	const char *codes[DC_MAX_WARNINGS];
	const char *info; //!< not a warning; NULL when there is none
};

//! Warnings of @p a against the comfort zone of @p g (see the README for the codes).
void
dc_judge(const struct dc_amount *a, const struct dc_geom *g, struct dc_verdict *v);

/*
 * Output: compact text or JSON from the same calls.
 */

struct dc_out
{
	FILE *f;
	bool json;
	bool first_result;
	bool first_group;
	bool first_key;
	bool in_group;
	uint32_t warned; //!< results with at least one warning
};

void
dc_out_begin(struct dc_out *o, const struct dc_geom *g);
void
dc_out_end(struct dc_out *o);
void
dc_out_result(struct dc_out *o, const char *kind, const char *name);
void
dc_out_result_end(struct dc_out *o);
void
dc_out_group(struct dc_out *o, const char *name);
void
dc_out_num(struct dc_out *o, const char *key, double v, int decimals);
void
dc_out_int(struct dc_out *o, const char *key, long v);
void
dc_out_str(struct dc_out *o, const char *key, const char *v);
//! The standard "amount" + "verdict" groups.
void
dc_out_amount(struct dc_out *o, const char *group, const struct dc_amount *a, const struct dc_geom *g);

/*
 * Inputs (dc_io.c).
 */

//! A float image, row 0 = top. Free @p v with free().
struct dc_image
{
	uint32_t w, h;
	uint32_t channels; //!< 1 (depth) or 3 (colour, 0..1)
	float *v;
};

/*!
 * Load a depth map: .pfm (Pf, float), .npy (2-D float32 / float64, C order),
 * .png / .jpg and other stb formats (8 or 16 bit, first channel, scaled to 0..1).
 * @p err receives a reason on failure.
 */
bool
dc_load_depth(const char *path, struct dc_image *out, char *err, size_t err_len);

//! Load a colour picture as 3 floats per pixel, 0..1.
bool
dc_load_color(const char *path, struct dc_image *out, char *err, size_t err_len);

//! The whole file in memory (NUL-terminated for convenience). Free with free().
uint8_t *
dc_read_file(const char *path, size_t *out_size);

/*
 * Meshes (dc_mesh.c).
 */

struct dc_mesh
{
	float *tri; //!< 9 floats per triangle
	size_t count;
	size_t cap;
};

bool
dc_mesh_load(const char *path, struct dc_mesh *out, char *err, size_t err_len);
void
dc_mesh_free(struct dc_mesh *m);
bool
dc_mesh_push(struct dc_mesh *m, const float a[3], const float b[3], const float c[3]);

/*!
 * Built-in shapes, y up, +z toward the viewer: "sphere", "cube", "slab"
 * (1 x 1 x 0.02, face toward the viewer), "ellipsoid:<rx>,<ry>,<rz>",
 * "box:<x>,<y>,<z>".
 */
bool
dc_mesh_shape(const char *spec, struct dc_mesh *out, char *err, size_t err_len);

struct dc_mesh_opts
{
	double margin;      //!< fit margin (0.8)
	double mm_per_unit; //!< > 0: this scale instead of the fit
	double yaw_deg;     //!< the object's turn at "load"
	uint32_t turn;      //!< yaw steps of the sweep over 360 degrees (0 = none)
	double front;       //!< the object rule's share of the depth range in front (1/3)
	double trim;        //!< its percentile trim (0.05)
	double shortcut;    //!< the shortcut's area percentile (0.75)
};

void
dc_mesh_opts_default(struct dc_mesh_opts *o);

//! One rule at one yaw.
struct dc_mesh_eval
{
	double glass;       //!< position of the glass along the view axis, model units
	double range_share; //!< share of the trimmed depth RANGE in front of the glass
	double area_share;  //!< share of the surface AREA in front of the glass
	struct dc_amount amount;
};

enum dc_mesh_rule
{
	DC_MESH_RULE_THIRD = 0,     //!< §2: one third of the 5-95 % range in front, read at every angle
	DC_MESH_RULE_AREA_LIVE = 1, //!< the shortcut, re-read at every angle
	DC_MESH_RULE_AREA_LOAD = 2, //!< the shortcut, read once at load (yaw_deg) and kept as the object turns
	//! The §2 rule as a renderer can afford it each frame: the glass from the
	//! first DC_MESH_SAMPLED_COUNT samples in draw order, judged against all of them.
	DC_MESH_RULE_THIRD_SAMPLED = 3,
	DC_MESH_RULE_COUNT = 4,
};

#define DC_MESH_SAMPLED_COUNT 2048u

extern const char *const dc_mesh_rule_names[DC_MESH_RULE_COUNT];

//! Opaque analysis state (surface samples, pivot, fit).
struct dc_mesh_frame;

struct dc_mesh_frame *
dc_mesh_frame_create(const struct dc_mesh *m, const struct dc_geom *g, const struct dc_mesh_opts *o);
void
dc_mesh_frame_destroy(struct dc_mesh_frame *f);
//! Model units -> metres.
double
dc_mesh_frame_scale(const struct dc_mesh_frame *f);
//! The sampled rule's glass at @p yaw_deg as a depth toward the viewer from the
//! model's origin, model units: the number the ports of the rule pin.
double
dc_mesh_frame_glass_from_origin(struct dc_mesh_frame *f, double yaw_deg);
//! The trimmed (5-95 %) depth range along the view axis at @p yaw_deg, model units.
double
dc_mesh_frame_depth_range(struct dc_mesh_frame *f, double yaw_deg);
void
dc_mesh_frame_eval(struct dc_mesh_frame *f, enum dc_mesh_rule rule, double yaw_deg, struct dc_mesh_eval *out);

//! Report one mesh (every rule, plus the sweep when opts->turn > 0).
bool
dc_mesh_report(struct dc_out *o,
               const char *name,
               const struct dc_mesh *m,
               const struct dc_geom *g,
               const struct dc_mesh_opts *opts);

/*
 * Pictures (dc_main.c), shared with the vectors.
 */

struct dc_depth_opts
{
	uint32_t kind; //!< XRT_CONV_DEPTH_*
	float scale, offset;
	const char *amount; //!< "runtime", "budget:<f>", "thickness:<m>", "relief:<scale>,<offset>", "none"
	double strength;
	double glass_h; //!< >= 0: this normalised nearness on the glass instead of the rule's
};

void
dc_depth_opts_default(struct dc_depth_opts *o);

bool
dc_depth_report(struct dc_out *o,
                const char *name,
                const struct dc_image *img,
                const struct dc_geom *g,
                const struct dc_depth_opts *opts,
                char *err,
                size_t err_len);

/*
 * Test vectors (dc_vectors.c).
 */

//! Write the vectors as JSON to @p f.
bool
dc_vectors_emit(FILE *f);
//! Recompute a vectors file with the reference; prints each mismatch. Returns the number of failures.
int
dc_vectors_check(const char *path);

#ifdef __cplusplus
}
#endif
