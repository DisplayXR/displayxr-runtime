// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Mirror pattern camera calibration solver: camera pose and intrinsics
 *         from views of the screen's own marker pattern in a real mirror.
 *
 * The camera of a display cannot see the display. A flat mirror held in front
 * of it shows the screen, which draws markers at known places. From several
 * such views, with the mirror tilted differently each time, this solver finds
 *
 *   - the camera pose relative to the display, 6 DoF (R, T with
 *     display point = T + R * camera point; T_z is observable here, unlike in
 *     the reflected-eye method of m_mirror_calib.h),
 *   - the camera's intrinsics for one stream mode: f, cx, cy and the radial
 *     terms k1, k2 (model "radial2"),
 *   - each view's mirror plane (a by-product).
 *
 * Model (docs/specs/runtime/tracking-provider-discovery.md section 6, "Mirror
 * pattern calibration"): a display point X = (x, y, 0) is p = R^T (X - T) in
 * the camera frame; mirror j (plane n_j . p = d_j) shows it at
 *
 *     p' = (I - 2 n_j n_j^T) p + 2 d_j n_j
 *
 *     x = -p'_x / p'_z,  y = -p'_y / p'_z,  r2 = x^2 + y^2,  s = 1 + k1 r2 + k2 r2^2
 *     u = cx + f x s,    v = cy + f y s
 *
 * Steps: a homography per view; a focal length from the planar constraints of
 * all views (or the caller's field of view when those are ill-conditioned);
 * the virtual pose of the mirrored screen per view; the real pose and the
 * mirror planes in closed form from the mirror constraint (the axis of
 * R'_j R'_k^T is perpendicular to both normals); then Levenberg-Marquardt on
 * the pixel residuals with a Huber loss, freeing the intrinsics in the order
 * pose + planes -> f -> k1 -> cx, cy -> k2. A step is kept only if the
 * leave-one-view-out error improves.
 *
 * **The gates are computed from the data, not from the residual.** A result
 * passes only if (a) each view is predicted about as well by a solve without
 * it as by the solve with it, and (b) the solution does not move when views
 * are taken away (each view dropped, and random halves). The formal standard
 * deviations (sigma^2 (J^T J)^-1) are reported and never gated on: they are
 * optimistic for this problem.
 *
 * **Degenerate input is refused, never "solved":** fewer than three usable
 * views, mirror normals that are parallel or all tilted about one axis, a
 * rank-deficient normal matrix.
 *
 * Pure C11, no platform calls, no camera, no file access. It allocates its
 * work space on the heap and frees it before it returns.
 *
 * @ingroup aux_math
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Most views one solve takes.
#define M_MIRROR_POSE_MAX_VIEWS 32

//! Most markers in the pattern, and so in one view.
#define M_MIRROR_POSE_MAX_MARKERS 64

//! The fewest usable views any solve needs (the gates ask for more).
#define M_MIRROR_POSE_MIN_SOLVE_VIEWS 3

enum m_mirror_pose_status
{
	M_MIRROR_POSE_OK = 0,                   //!< Solved and every gate passed (warnings possible)
	M_MIRROR_POSE_ERROR_INVALID_INPUT = 1,  //!< NULL, NaN, counts out of range, an unknown marker
	M_MIRROR_POSE_ERROR_CONDITIONS = 2,     //!< A capture condition rules the set out (acrylic, autofocus, ...)
	M_MIRROR_POSE_ERROR_TOO_FEW_VIEWS = 3,  //!< Fewer than three usable views
	M_MIRROR_POSE_ERROR_DEGENERATE = 4,     //!< Normals parallel / tilted about one axis / rank deficient
	M_MIRROR_POSE_ERROR_NO_CONVERGENCE = 5, //!< The fit did not reach a usable solution
	M_MIRROR_POSE_REJECTED_SET = 6,         //!< The set of views is not good enough to solve (see reject_flags)
	M_MIRROR_POSE_REJECTED_QUALITY = 7,     //!< Solved, but a gate rejects the result (see reject_flags)
};

/*!
 * Gates, as bits of @ref m_mirror_pose_result::reject_flags and ::warn_flags.
 * A reject bit means the result must not be stored.
 */
enum m_mirror_pose_gate
{
	M_MIRROR_POSE_GATE_VIEWS = 1u << 0,             //!< Too few accepted views
	M_MIRROR_POSE_GATE_TILT = 1u << 1,              //!< Too little measured tilt, or tilt in one direction only
	M_MIRROR_POSE_GATE_DISTANCES = 1u << 2,         //!< No second mirror distance
	M_MIRROR_POSE_GATE_RMS = 1u << 3,               //!< Reprojection RMS
	M_MIRROR_POSE_GATE_LEAVE_ONE_OUT = 1u << 4,     //!< Leave-one-view-out RMS against the in-sample RMS
	M_MIRROR_POSE_GATE_SPREAD_TXY = 1u << 5,        //!< Subset spread of T_x or T_y
	M_MIRROR_POSE_GATE_SPREAD_TZ = 1u << 6,         //!< Subset spread of T_z (its own line)
	M_MIRROR_POSE_GATE_SPREAD_FOCAL = 1u << 7,      //!< Subset spread of f
	M_MIRROR_POSE_GATE_SPREAD_ANGLE = 1u << 8,      //!< Subset spread of a rotation angle
	M_MIRROR_POSE_GATE_OUTLIERS = 1u << 9,          //!< Views dropped as outliers
	M_MIRROR_POSE_GATE_CORR_F_TZ = 1u << 10,        //!< Correlation of f with T_z
	M_MIRROR_POSE_GATE_CORR_F_DISTANCE = 1u << 11,  //!< Correlation of f with the mean mirror distance
	M_MIRROR_POSE_GATE_FOCAL_UNVERIFIED = 1u << 12, //!< f is the caller's prior and the data did not refine it
	M_MIRROR_POSE_GATE_MIRROR = 1u << 13,           //!< Mirror material (acrylic refused, unknown warned)
	M_MIRROR_POSE_GATE_FOCUS = 1u << 14, //!< Autofocus not locked, or the far views ask for another f than the near
	M_MIRROR_POSE_GATE_FRAMING = 1u << 15, //!< Automatic framing on (refused), unknown (warned)
};

//! What became of one input view.
enum m_mirror_pose_view_state
{
	M_MIRROR_POSE_VIEW_USED = 0,
	M_MIRROR_POSE_VIEW_REFUSED_MARKERS = 1,   //!< Fewer markers than the per-view minimum
	M_MIRROR_POSE_VIEW_REFUSED_COVERAGE = 2,  //!< The markers cover too little of the picture
	M_MIRROR_POSE_VIEW_REFUSED_DIRECT = 3,    //!< A marker is not mirrored: not a mirror view
	M_MIRROR_POSE_VIEW_REFUSED_REDUNDANT = 4, //!< Too close to a view already taken: no new information
	M_MIRROR_POSE_VIEW_OUTLIER = 5,           //!< Dropped by the fit
};

enum m_mirror_pose_mirror
{
	M_MIRROR_POSE_MIRROR_GLASS = 0,
	M_MIRROR_POSE_MIRROR_ACRYLIC = 1, //!< Not flat: refused
	M_MIRROR_POSE_MIRROR_UNKNOWN = 2,
};

enum m_mirror_pose_focus
{
	M_MIRROR_POSE_FOCUS_LOCKED = 0,
	M_MIRROR_POSE_FOCUS_FIXED = 1,
	M_MIRROR_POSE_FOCUS_AUTO = 2, //!< Refocusing changes f between the two distances: refused
	M_MIRROR_POSE_FOCUS_UNKNOWN = 3,
};

enum m_mirror_pose_framing
{
	M_MIRROR_POSE_FRAMING_OFF = 0,
	M_MIRROR_POSE_FRAMING_ON = 1, //!< The stream mode moves: refused
	M_MIRROR_POSE_FRAMING_UNKNOWN = 2,
};

//! Where the focal length the fit started from came from.
enum m_mirror_pose_focal_source
{
	M_MIRROR_POSE_FOCAL_PLANAR = 0, //!< The planar constraints of the views
	M_MIRROR_POSE_FOCAL_PRIOR = 1,  //!< The caller's field of view (the planar step was ill-conditioned)
};

/*!
 * One marker of the pattern: its four corners on the display, metres, display
 * frame (origin at the centre of the active area, +X right, +Y up), in the
 * pattern's order: top-left, top-right, bottom-right, bottom-left as drawn.
 */
struct m_mirror_pose_marker
{
	int id;
	double corners_m[4][2];
};

//! One marker as a view saw it: the same four corners, raw-picture pixels (u right, v down).
struct m_mirror_pose_marker_obs
{
	int marker; //!< Index into @ref m_mirror_pose_input::pattern
	double corners_px[4][2];
};

struct m_mirror_pose_view
{
	int index; //!< The caller's name for the view (echoed)
	int marker_count;
	struct m_mirror_pose_marker_obs markers[M_MIRROR_POSE_MAX_MARKERS];
};

//! Everything the solver reads. Large: allocate it on the heap.
struct m_mirror_pose_input
{
	int image_width;         //!< The stream mode's width, pixels
	int image_height;        //!< The stream mode's height, pixels
	double display_width_m;  //!< The active area, as used for the pattern (for the built-in check only)
	double display_height_m; //!< "
	enum m_mirror_pose_mirror mirror;
	enum m_mirror_pose_focus focus;
	enum m_mirror_pose_framing framing;

	int marker_count;
	struct m_mirror_pose_marker pattern[M_MIRROR_POSE_MAX_MARKERS];

	int view_count;
	struct m_mirror_pose_view views[M_MIRROR_POSE_MAX_VIEWS];
};

//! A reject threshold and its warn threshold.
struct m_mirror_pose_limit
{
	double reject;
	double warn;
};

/*!
 * Thresholds. The defaults are the spec's starting values; pixel values are
 * given for a 640-wide picture and scale with the image width.
 */
struct m_mirror_pose_options
{
	double prior_hfov_deg; //!< The provider's horizontal field of view, used when the planar focal step fails
	bool no_distortion;    //!< Keep k1 = k2 = 0 (the "fit redone without them" path)
	int max_iterations;    //!< LM iterations per fit; <= 0 = 60
	double huber_px;       //!< Huber threshold at 640 wide; <= 0 = 1.0
	int half_subsets;      //!< Random half-sets for the subset spread; < 0 = 12, 0 = none, 1 or 2 = too few (rejects)

	// Per view.
	int min_markers;                //!< 6
	double min_coverage;            //!< 0.15 of the picture's width AND of its height
	double redundant_angle_deg;     //!< 5: mirror normal this close to an earlier view ...
	double redundant_distance_frac; //!< 0.15: ... and distance this close = no new information

	// The set, before the intrinsics are freed.
	int min_views;             //!< 8 accepted views
	double min_tilt_deg;       //!< 20: virtual-screen tilt (twice the mirror's) that counts as tilted
	int min_tilted_views;      //!< 3 views tilted that much, in two directions that are not parallel
	double min_distance_ratio; //!< 1.4: far mirror distance / near (second farthest / second nearest)

	// The result.
	struct m_mirror_pose_limit rms_px;           //!< 0.6 / 0.3 at 640 wide
	struct m_mirror_pose_limit loo_ratio;        //!< 2 / 1.5
	struct m_mirror_pose_limit spread_txy_m;     //!< 0.003 / 0.0015
	struct m_mirror_pose_limit spread_tz_m;      //!< 0.012 / 0.006 (own line: several times T_x, T_y)
	struct m_mirror_pose_limit spread_focal_rel; //!< 0.015 / 0.007
	struct m_mirror_pose_limit spread_angle_deg; //!< 0.5 / 0.25
	struct m_mirror_pose_limit outlier_fraction; //!< 0.25 / 0 (any)
	struct m_mirror_pose_limit correlation;      //!< 0.98 / 0.95
	struct m_mirror_pose_limit focus_shift_rel;  //!< 0.015 / 0.010: far views' f against near views' f
};

//! The spec's starting values.
void
m_mirror_pose_options_init(struct m_mirror_pose_options *opt);

//! Large (per-view arrays): allocate it on the heap.
struct m_mirror_pose_result
{
	enum m_mirror_pose_status status;
	char reason[256];      //!< Human reason when not OK; "" on success
	uint32_t reject_flags; //!< @ref m_mirror_pose_gate bits that reject
	uint32_t warn_flags;   //!< @ref m_mirror_pose_gate bits that warn

	/*!
	 * True when the fields below hold a solution (OK and REJECTED_QUALITY).
	 * On REJECTED_QUALITY they are for the report only: not to be stored.
	 */
	bool solved;

	// Pose.
	double t_m[3];    //!< Camera position in display space
	double q[4];      //!< Camera orientation x, y, z, w (camera frame -> display frame)
	double r[9];      //!< The same rotation, row-major
	double pitch_deg; //!< R = Rz(roll) * Ry(yaw) * Rx(pitch); + pitch = optical axis tilted DOWN
	double yaw_deg;
	double roll_deg;

	// Intrinsics (model "radial2"; fx = fy).
	double fx, fy, cx, cy;
	double k[2];
	bool freed_focal; //!< f was refined from the pixel residuals
	bool freed_k1;
	bool freed_principal; //!< cx, cy were moved off the image centre
	bool freed_k2;
	enum m_mirror_pose_focal_source focal_source;
	double hfov_deg; //!< 2 atan(width / 2f)

	// Formal standard deviations at the solution. REPORTED ONLY, never a gate. 0 for a value not freed.
	double sigma_t_m[3];
	double sigma_angle_deg[3]; //!< Small rotations about the camera's x, y, z axes
	double sigma_f, sigma_cx, sigma_cy;
	double sigma_k[2];
	double corr_f_tz;       //!< Correlation of f with T_z
	double corr_f_distance; //!< Correlation of f with the mean mirror distance

	// Spread over view subsets (each view dropped; random halves): the gate.
	double spread_t_m[3];
	double spread_focal_rel;    //!< Spread of f / f
	double spread_angle_deg[3]; //!< pitch, yaw, roll
	double spread_principal_px[2];
	int subset_count; //!< Subset solves behind the spread

	// Residuals.
	double rms_px;      //!< sqrt(mean over corners of du^2 + dv^2), used views
	double max_px;      //!< Largest corner error, used views
	double loo_rms_px;  //!< The same RMS with each view predicted by a solve without it
	double loo_ratio;   //!< loo_rms_px / rms_px
	double pixel_scale; //!< image_width / 640: what the pixel thresholds were multiplied by

	/*!
	 * The refocus check: one more fit with the far views on their own focal
	 * length; this is f_far / f_near - 1 (NaN when the views do not split into
	 * two distances). A camera that refocused between the distances shows up
	 * here and nowhere else: the common-f fit hides it in T_z and f.
	 */
	double focal_far_near_rel;

	// The set.
	int view_count;    //!< Input views
	int used_count;    //!< Views in the final fit
	int refused_count; //!< Views refused before the fit (markers, coverage, direct, redundant)
	int outlier_count; //!< Views dropped by the fit
	int tilted_views;  //!< Used views tilted by min_tilt_deg or more
	bool tilt_two_directions;
	double distance_ratio; //!< Far / near mirror distance (second farthest / second nearest)

	// Per input view.
	int view_index[M_MIRROR_POSE_MAX_VIEWS];
	enum m_mirror_pose_view_state view_state[M_MIRROR_POSE_MAX_VIEWS];
	double view_normal[M_MIRROR_POSE_MAX_VIEWS][3];    //!< Mirror normal, camera frame, camera -> mirror
	double view_distance_m[M_MIRROR_POSE_MAX_VIEWS];   //!< Mirror distance d_j
	double view_tilt_deg[M_MIRROR_POSE_MAX_VIEWS];     //!< Tilt of the virtual screen from the camera axis
	double view_tilt_dir_deg[M_MIRROR_POSE_MAX_VIEWS]; //!< Its direction in the picture plane
	double view_rms_px[M_MIRROR_POSE_MAX_VIEWS];
	double view_loo_rms_px[M_MIRROR_POSE_MAX_VIEWS];

	/*!
	 * Reported, NEVER an input and never a gate: does this look like a camera
	 * built into the bezel? Outside these the result is still shown, with
	 * "this does not look like a built-in camera - check the panel size".
	 */
	double rotation_from_identity_deg;
	double bezel_distance_m; //!< Distance of (T_x, T_y) from the edge of the active area
	bool looks_built_in;     //!< R within 3 deg of identity, |T_z| < 10 mm, within 20 mm of the edge

	int iterations; //!< LM iterations of the final fit
};

/*!
 * Solve. Always fills @p out (status, reason, flags). True on M_MIRROR_POSE_OK only.
 * @p opt NULL = the defaults.
 */
bool
m_mirror_pose_solve(const struct m_mirror_pose_input *in,
                    const struct m_mirror_pose_options *opt,
                    struct m_mirror_pose_result *out);

/*!
 * The observation model, for one point: where the camera sees the display
 * point (@p x_m, @p y_m, 0) in mirror (@p n, @p d). @p r row-major, camera ->
 * display. False when the reflected point is not in front of the camera.
 */
bool
m_mirror_pose_project(const double r[9],
                      const double t_m[3],
                      double f,
                      double cx,
                      double cy,
                      double k1,
                      double k2,
                      const double n[3],
                      double d,
                      double x_m,
                      double y_m,
                      double uv[2]);

//! The reflected point itself, camera frame: p' = (I - 2 n n^T) R^T (X - T) + 2 d n.
void
m_mirror_pose_reflect(
    const double r[9], const double t_m[3], const double n[3], double d, double x_m, double y_m, double out_cam[3]);

//! What a provider computes for a pixel, without distortion: dir ~ (-(u - cx)/f, -(v - cy)/f, 1), unit length.
void
m_mirror_pose_pixel_to_direction(double f, double cx, double cy, double u, double v, double out_dir[3]);

/*!
 * Signed area of four corners, 1/2 sum(u_i v_i+1 - u_i+1 v_i). With the
 * pattern's corner order it is negative in a mirror view and positive in a
 * direct one (pixel v runs down).
 */
double
m_mirror_pose_signed_area(const double corners[4][2]);

const char *
m_mirror_pose_status_str(enum m_mirror_pose_status status);

const char *
m_mirror_pose_view_state_str(enum m_mirror_pose_view_state state);

//! The name of ONE gate bit ("views", "tilt", ...); "?" for anything else.
const char *
m_mirror_pose_gate_str(uint32_t gate);

//! Number of gate bits defined (bits 0 .. count - 1).
#define M_MIRROR_POSE_GATE_COUNT 16

#ifdef __cplusplus
}
#endif
