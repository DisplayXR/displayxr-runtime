// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_stereo_camera (ADR-043) R2: vendor-neutral stereo
 *         rectification — Bouguet rectification to a parallel pair with zero
 *         disparity at infinity, cropped to the valid region, applied as a
 *         per-pixel remap LUT. No OpenCV dependency; the numbers follow
 *         OpenCV's `stereoRectify(..., CALIB_ZERO_DISPARITY, alpha = 0)` +
 *         `initUndistortRectifyMap` (golden-tested against OpenCV-generated
 *         fixtures in tests_stereo_rectify).
 *
 * Three layers, so a GPU path can replace only the last one:
 *
 *  1. **Geometry** — @ref u_stereo_rectify_compute: from the RAW calibration
 *     (per-eye K + distortion, OpenCV extrinsics `x_R = R x_L + T`) to the
 *     rectified rotations R1/R2, the common focal and principal point, the
 *     projection matrices P1/P2 and the baseline. Pure math, no allocation.
 *  2. **Maps** — @ref u_stereo_rectify_map_point / @ref
 *     u_stereo_rectify_build_map: for each OUTPUT pixel, the RAW source
 *     position (float). A float map is what a GPU backend uploads (RG32F
 *     texture sampled bilinearly in a compute/fragment pass).
 *  3. **CPU backend** — @ref u_stereo_rectify_lut: the maps over the whole
 *     side-by-side image, applied per plane (GRAY8 = 1 channel, NV12 = a
 *     full-res Y LUT + a half-res 2-channel UV LUT, BGRA8 = 4 channels) as an
 *     8-bit-fraction bilinear sample, either from per-pixel fixed-point taps
 *     or (the default on arm64) from a coarse grid of exact positions
 *     interpolated per row, with NEON kernels.
 *
 * Conventions: pixel centres at integer coordinates (OpenCV), intrinsics fx
 * fy cx cy with zero skew, distortion coefficients in OpenCV order
 * (k1 k2 p1 p2 k3 k4 k5 k6 for RADTAN5/8; k1..k4 for KB4 fisheye).
 *
 * @ingroup aux_util
 */

#pragma once

#include "xrt/xrt_compiler.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

//! Lens models (values equal xrt_plugin_stereo_camera_distortion).
enum u_stereo_rectify_model
{
	U_STEREO_RECTIFY_MODEL_NONE = 0,
	U_STEREO_RECTIFY_MODEL_RADTAN5 = 1,
	U_STEREO_RECTIFY_MODEL_RADTAN8 = 2,
	U_STEREO_RECTIFY_MODEL_KB4 = 3,
};

//! One eye's pinhole + lens model.
struct u_stereo_rectify_lens
{
	double fx, fy, cx, cy;
	uint32_t model; //!< enum u_stereo_rectify_model
	double d[8];    //!< OpenCV order
};

//! The RAW calibration of a pair.
struct u_stereo_rectify_input
{
	//! Per-eye size of the frames to rectify.
	uint32_t width, height;
	//! Per-eye size the intrinsics describe; 0 = same as the frames. When it
	//! differs, K is rescaled (pixel-centre aware); distortion is unitless.
	uint32_t calib_width, calib_height;
	struct u_stereo_rectify_lens eye[2];
	//! OpenCV extrinsics: x_right = R * x_left + T (T in any unit, e.g. mm).
	double R[3][3];
	double T[3];
	/*!
	 * Online vertical-alignment correction (the service's refinement, see
	 * u_stereo_vrefine.h); both 0 = none, the plain Bouguet result. The
	 * calibration leaves the RIGHT eye's rows displaced by
	 *   D(y) = v_offset + v_slope * y      (normalized rectified units,
	 *                                       y = (v - cy) / f)
	 * relative to the left eye's. The correction is split symmetrically: the
	 * output row of eye e samples the uncorrected rectified row
	 *   y_src = y * (1 + s_e * v_slope / 2) + s_e * v_offset / 2,
	 * s_left = -1, s_right = +1 — a per-eye vertical affine in normalized
	 * rectified coordinates (equivalently a per-eye rectification homography
	 * diag(1, 1 + s_e B/2, 1) + a row shift, folded into the maps). Rows then
	 * agree to second order (B^2, A*B ~ 1e-5). Because it is folded in BEFORE
	 * the principal point and the alpha = 0 crop are computed, the result's f /
	 * cx / cy / P1 / P2 describe the corrected frames: one pinhole for both
	 * eyes and a pure +x baseline, exactly the contract of a rectified pair.
	 */
	double v_offset, v_slope;
};

//! The rectified geometry.
struct u_stereo_rectify_result
{
	uint32_t width, height; //!< per eye, unchanged by rectification
	//! RAW intrinsics rescaled to the frame size (what the maps sample).
	struct u_stereo_rectify_lens raw[2];
	//! Rectified-from-raw rotation per eye (OpenCV R1, R2).
	double rot[2][3][3];
	//! Rectified intrinsics shared by both eyes: fx = fy = f, one principal
	//! point (CALIB_ZERO_DISPARITY: a point at infinity has zero disparity).
	double f, cx, cy;
	//! OpenCV P1, P2; P[1][0][3] = f * Tx (units of T; Tx < 0 when the right
	//! camera is at +x).
	double P[2][3][4];
	//! |T|, units of T.
	double baseline;
	//! Rectified translation R2 * T (≈ (-baseline, 0, 0)), units of T.
	double t_rect[3];
	//! The valid-region zoom applied to f (alpha = 0): >= 1 when the lens and
	//! rotations would otherwise leave black borders.
	double crop_scale;
	//! The vertical correction folded in (copied from the input).
	double v_offset, v_slope;
};

/*!
 * Bouguet rectification of @p in, horizontal pair, zero disparity at
 * infinity, cropped so every output pixel of both eyes samples inside its raw
 * image (no black corners), per-eye size unchanged, no convergence shear.
 * @return false on a degenerate calibration (zero baseline, non-positive
 *         focal, a vertical pair, or a rotation that does not converge).
 */
bool
u_stereo_rectify_compute(const struct u_stereo_rectify_input *in, struct u_stereo_rectify_result *out);

/*!
 * Map one rectified pixel (@p u, @p v) of eye @p eye to its RAW source pixel.
 * @return false when the ray points behind the raw camera.
 */
bool
u_stereo_rectify_map_point(
    const struct u_stereo_rectify_result *r, uint32_t eye, double u, double v, double *out_x, double *out_y);

/*!
 * @ref u_stereo_rectify_map_point for a RAW frame of eye @p eye captured at a
 * different instant than the pair's reference ("frame motion"): the raw camera
 * of that eye turned by @p early_from_late between the reference instant (the
 * other eye's capture, "early") and its own capture ("late").
 *
 * @p early_from_late is a row-major 3x3 rotation in that eye's RAW camera
 * frame (OpenCV axes: +x along the rows, +y down, +z forward) with
 * d_early = M * d_late for the direction d of one static world point — the
 * convention of xrt_plugin_stereo_camera_frame_motion::late_eye_rotation. The
 * output pixel's raw ray (the camera at the early instant) is sampled where
 * the late frame saw that direction, M^T * d_early. NULL = no motion: exactly
 * u_stereo_rectify_map_point (bit-identical). A rotation about +y by theta
 * moves the eye's picture by about +f tan(theta) pixels in x.
 */
bool
u_stereo_rectify_map_point_motion(const struct u_stereo_rectify_result *r,
                                  uint32_t eye,
                                  double u,
                                  double v,
                                  const double early_from_late[9],
                                  double *out_x,
                                  double *out_y);

/*!
 * The inverse of @ref u_stereo_rectify_map_point: the rectified (output) pixel
 * of eye @p eye where the RAW pixel (@p u, @p v) lands, correction included.
 * @return false when the ray points behind the rectified camera.
 */
bool
u_stereo_rectify_rect_from_raw(
    const struct u_stereo_rectify_result *r, uint32_t eye, double u, double v, double *out_u, double *out_v);

/*!
 * Float map of eye @p eye on a grid subsampled by @p sub (1 = full
 * resolution; 2 = NV12 chroma: output sample (x, y) sits at full-res
 * (2x + 0.5, 2y + 0.5) and the result is in half-res source coordinates).
 * @p map_xy gets 2 floats per output sample, row-major,
 * (width/sub) x (height/sub) samples. Samples whose source falls outside the
 * raw image are written as (-1, -1).
 * @return the number of valid samples.
 */
uint32_t
u_stereo_rectify_build_map(const struct u_stereo_rectify_result *r, uint32_t eye, uint32_t sub, float *map_xy);

/*!
 * Forward lens model: undistorted normalized (x, y) -> distorted normalized.
 */
void
u_stereo_rectify_distort(const struct u_stereo_rectify_lens *lens, double x, double y, double *out_x, double *out_y);

/*!
 * Inverse lens model: RAW pixel -> undistorted normalized coordinates
 * (iterative, converged to 1e-12).
 */
void
u_stereo_rectify_undistort_pixel(
    const struct u_stereo_rectify_lens *lens, double u, double v, double *out_x, double *out_y);

//! Rotation vector (axis * angle, radians) -> matrix.
void
u_stereo_rectify_rodrigues(const double rvec[3], double out[3][3]);

//! Rotation matrix -> rotation vector (axis * angle, radians).
void
u_stereo_rectify_rodrigues_inv(const double m[3][3], double out_rvec[3]);


/*
 *
 * CPU backend: fixed-point bilinear LUT over the whole SBS image.
 *
 */

//! One output sample: top-left source tap + 8-bit fractions. sx < 0 = black.
struct u_stereo_rectify_tap
{
	int16_t sx, sy;
	uint8_t wx, wy; //!< fraction * 256, 0..255 (the 256 case folds into the next tap)
};

/*!
 * Grid request for @ref u_stereo_rectify_lut_init_ex: pick the step per plane
 * by measurement, the coarsest of 16 and 8 whose interpolated source position
 * stays within @ref U_STEREO_RECTIFY_GRID_MAX_ERR_PX of the exact map on every
 * output sample (and the per-pixel taps if neither does).
 */
#define U_STEREO_RECTIFY_GRID_AUTO 1

//! The accuracy budget of the automatic grid step, in source samples.
#define U_STEREO_RECTIFY_GRID_MAX_ERR_PX 0.05

struct u_stereo_rectify_lut
{
	uint32_t width;  //!< SBS width of this plane (samples)
	uint32_t height; //!< rows of this plane
	uint32_t sub;    //!< 1 = full-res, 2 = NV12 chroma
	uint32_t valid;  //!< taps that sample inside the raw image
	//! Per-pixel taps (width x height); NULL when the coarse grid is used.
	struct u_stereo_rectify_tap *taps;

	/*!
	 * Coarse-grid map (the default): the exact source position is kept only
	 * at every @ref grid -th output sample in x and y, as 16.16 fixed point,
	 * and the remap interpolates it per pixel (bilinear in the grid, then the
	 * usual bilinear sample of the source). 0 = per-pixel taps.
	 */
	uint32_t grid;
	uint32_t grid_shift; //!< log2(grid)
	uint32_t gw, gh;     //!< grid nodes per eye in x / y
	//! [eye][gh][gw] x then y, 16.16 source position in this eye's half.
	int32_t *gxy;
	/*!
	 * [row][eye] the fast run [k0, k1): the grid spans whose samples are all
	 * valid and all sample strictly inside the eye (no clamp needed), which
	 * the fast kernels take. Other spans go sample by sample.
	 */
	uint16_t *span;
	//! [row][SBS sample] one bit: the exact map is inside the raw image (else
	//! the output is black, exactly as the taps make it).
	uint8_t *valid_bits;
	//! Largest |grid position - exact map| over the valid samples, measured
	//! when the grid was built (source samples of this plane).
	double grid_max_err;
	//! Use the NEON kernels of the grid path (arm64 only; false = scalar).
	bool neon;
};

/*!
 * Build the SBS LUT for one plane: the left eye fills x < width/2, the right
 * eye x >= width/2 (sampling its own half of the source).
 *
 * The representation follows two debug options, read once:
 * `DXR_STEREO_RECTIFY_GRID` (unset = the build's default: the coarse grid on
 * arm64, where the NEON kernels exist, the per-pixel taps elsewhere, where the
 * scalar grid kernel is slower than the taps; 0 = the per-pixel tap LUT, the
 * pre-grid path; 1 = the coarse grid with its step picked by measurement, see
 * @ref U_STEREO_RECTIFY_GRID_AUTO; 8, 16 or 32 = that step) and
 * `DXR_STEREO_RECTIFY_NEON` (default on: the NEON kernels on arm64; 0 = the
 * scalar grid kernels, for A/B).
 * @return false on allocation failure or an extent the tap format cannot hold.
 */
bool
u_stereo_rectify_lut_init(struct u_stereo_rectify_lut *lut, const struct u_stereo_rectify_result *r, uint32_t sub);

/*!
 * @ref u_stereo_rectify_lut_init with an explicit representation: @p grid 0 =
 * per-pixel taps, @ref U_STEREO_RECTIFY_GRID_AUTO, or a step of 8, 16 or 32;
 * @p neon = use the NEON kernels where the build has them. When the grid
 * cannot be built (or, for AUTO, no step meets the accuracy budget) the LUT
 * falls back to the per-pixel taps.
 */
bool
u_stereo_rectify_lut_init_ex(
    struct u_stereo_rectify_lut *lut, const struct u_stereo_rectify_result *r, uint32_t sub, uint32_t grid, bool neon);

/*!
 * The active remap path, for logs: "lut" (per-pixel taps) or "gridN", then
 * "/neon" or "/scalar" (e.g. "grid16/neon").
 */
const char *
u_stereo_rectify_lut_path(const struct u_stereo_rectify_lut *lut);

/*!
 * The source position the grid path samples for output sample (@p x, @p y)
 * of the SBS plane, before the border clamp (eye-local, in this plane's
 * samples). For measuring the grid's interpolation error against the exact
 * map; false when the LUT has no grid or the sample is outside the plane.
 */
bool
u_stereo_rectify_lut_grid_position(
    const struct u_stereo_rectify_lut *lut, uint32_t x, uint32_t y, double *out_x, double *out_y);

//! True when this build has the NEON kernels (arm64).
bool
u_stereo_rectify_have_neon(void);

/*!
 * Deep copy of a coarse-grid LUT (@p src->grid != 0). @p dst is overwritten
 * (not finished first). @return false when @p src has no grid or on
 * allocation failure (@p dst then holds nothing).
 */
bool
u_stereo_rectify_lut_clone(struct u_stereo_rectify_lut *dst, const struct u_stereo_rectify_lut *src);

/*!
 * Frame motion, per frame: rebuild eye @p eye of the coarse-grid LUT @p lut
 * (built for @p r) for a raw frame of that eye turned by @p early_from_late
 * (see @ref u_stereo_rectify_map_point_motion; NULL = no motion). Only that
 * eye's grid nodes (gw x gh map evaluations), its fast-run spans and its
 * validity bits change; the other eye is untouched. Spans and validity are
 * derived from the interpolated grid positions (the exact map is not
 * evaluated per sample, so grid_max_err and valid are not updated): a sample
 * is black when its grid position falls outside the raw image.
 *
 * @return false when @p lut has no grid, @p r does not match it, or a ray
 *         leaves the representable range; the eye's contents are then
 *         undefined — restore them with @ref u_stereo_rectify_lut_copy_eye.
 */
bool
u_stereo_rectify_lut_set_eye_motion(struct u_stereo_rectify_lut *lut,
                                    const struct u_stereo_rectify_result *r,
                                    uint32_t eye,
                                    const double early_from_late[9]);

/*!
 * Copy eye @p eye's grid nodes, spans and validity bits from @p src into
 * @p dst (two grid LUTs of the same shape, e.g. a clone and its original):
 * undoes @ref u_stereo_rectify_lut_set_eye_motion bit for bit.
 * @return false when the shapes differ.
 */
bool
u_stereo_rectify_lut_copy_eye(struct u_stereo_rectify_lut *dst, const struct u_stereo_rectify_lut *src, uint32_t eye);

void
u_stereo_rectify_lut_fini(struct u_stereo_rectify_lut *lut);

/*!
 * Remap one plane of @p channels interleaved 8-bit channels (1, 2 or 4).
 * @p src / @p dst are SBS planes of lut->width x lut->height samples.
 */
void
u_stereo_rectify_lut_apply(const struct u_stereo_rectify_lut *lut,
                           uint32_t channels,
                           const uint8_t *src,
                           uint32_t src_pitch,
                           uint8_t *dst,
                           uint32_t dst_pitch);

/*!
 * Remap rows [@p y0, @p y1) only — the unit a threaded CPU path splits on.
 */
void
u_stereo_rectify_lut_apply_rows(const struct u_stereo_rectify_lut *lut,
                                uint32_t channels,
                                const uint8_t *src,
                                uint32_t src_pitch,
                                uint8_t *dst,
                                uint32_t dst_pitch,
                                uint32_t y0,
                                uint32_t y1);

#ifdef __cplusplus
}
#endif
