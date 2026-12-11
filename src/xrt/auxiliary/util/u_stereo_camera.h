// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_stereo_camera (ADR-043) platform-neutral building blocks:
 *         the per-stream latest-wins pinned ring, the frame-rate decimator,
 *         plane layout + format conversion, the per-consumer persistent id,
 *         and a block-matching disparity probe.
 *
 * Pure logic — no threads, no OS handles — so the service's camera manager
 * (ipc_server_stereo_camera.c), the sim_display fake and `displayxr-cli
 * camera` share one tested implementation (tests_stereo_camera).
 *
 * @ingroup aux_util
 */

#pragma once

#include "xrt/xrt_compiler.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif


/*
 *
 * Latest-wins ring with one consumer pin.
 *
 * One ring per stream. The camera thread writes into a slot that is neither
 * the latest published slot nor the one the consumer has pinned, then
 * publishes it. An acquire hands out the latest slot IF it is newer than the
 * last one this stream acquired and pins it: the slot stays byte-stable until
 * the next acquire. Three slots are therefore always enough. Frames the
 * consumer did not acquire in time are skipped, never queued.
 *
 */

#define U_STEREO_CAMERA_RING_SLOTS 3

struct u_stereo_camera_ring
{
	int32_t latest;             //!< slot of the newest published frame, -1 = none
	int32_t pinned;             //!< slot the consumer holds, -1 = none
	int32_t writing;            //!< slot handed out by begin_write, -1 = none
	uint64_t latest_seq;        //!< sequence of @ref latest (0 = none)
	uint64_t last_acquired_seq; //!< sequence of the last acquire (0 = none)
	bool latest_acquired;       //!< the consumer has taken @ref latest

	uint64_t published; //!< frames published to this ring
	uint64_t skipped;   //!< published frames superseded before any acquire
	uint64_t acquired;  //!< successful acquires
};

void
u_stereo_camera_ring_init(struct u_stereo_camera_ring *r);

//! A slot that is neither latest nor pinned. Always succeeds (3 slots).
int32_t
u_stereo_camera_ring_begin_write(struct u_stereo_camera_ring *r);

//! Publish the slot from begin_write as the newest frame @p seq (> 0).
void
u_stereo_camera_ring_publish(struct u_stereo_camera_ring *r, int32_t slot, uint64_t seq);

//! Abandon a begin_write (conversion failed): the slot stays free.
void
u_stereo_camera_ring_abort_write(struct u_stereo_camera_ring *r);

/*!
 * Pin and return the newest frame if newer than the last acquire. The
 * previous pin is released first (it is only valid until the next acquire).
 * @return false = NOT READY (the previous pin is kept).
 */
bool
u_stereo_camera_ring_acquire(struct u_stereo_camera_ring *r, int32_t *out_slot, uint64_t *out_seq);

/*!
 * Drop the pin and forget the latest frame — used on suspension so the last
 * image does not linger for a consumer that may no longer see frames.
 */
void
u_stereo_camera_ring_clear(struct u_stereo_camera_ring *r);


/*
 *
 * Decimation: never interpolate, never burst.
 *
 */

struct u_stereo_camera_decimator
{
	int64_t period_ns; //!< 0 = pass everything
	int64_t next_due_ns;
	bool started;
	int64_t last_t_ns;      //!< the previous source frame's stamp (0 = none yet)
	int64_t last_accept_ns; //!< the last delivered frame's stamp
	int64_t src_period_ns;  //!< the source's frame period: the median of the last steps (0 = not yet)
	int64_t steps_ns[9];    //!< the last steps between source frames
	uint32_t n_steps;       //!< steps seen (the ring holds the newest 9)
};

/*!
 * @p max_rate <= 0 or >= @p source_rate = pass everything.
 *
 * Two rules, chosen per frame from the source period the stamps show (seeded
 * by @p source_rate, 0 = unknown):
 *
 * - The source runs at (nearly, within 5 %) a whole multiple n >= 2 of the
 *   asked rate (59 fps into 30, 60 into 30, 30 into 15): every n-th frame,
 *   counted from the last delivered one. A due time on the consumer's own
 *   grid would beat against the source instead: 59 fps into 30 gave 34 ms
 *   steps with a 17 ms step every ~0.8 s and 51 ms ones around it, which a
 *   moving picture shows as jerks. When the frame it wanted never arrived
 *   (the camera thread skipped it), the next one is taken.
 * - Otherwise (30 into 20): the due-time grid, with a tenth of a period of
 *   slack for jitter.
 *
 * Neither interpolates, and neither bursts after a pause.
 */
void
u_stereo_camera_decimator_init(struct u_stereo_camera_decimator *d, float max_rate, float source_rate);

//! Should the frame stamped @p t_ns be delivered?
bool
u_stereo_camera_decimator_accept(struct u_stereo_camera_decimator *d, int64_t t_ns);

/*!
 * Would @ref u_stereo_camera_decimator_accept return true for @p t_ns right
 * now? Changes nothing (it runs accept on a copy, so the answer is accept's
 * by construction): the camera thread asks it BEFORE rectifying a frame (is
 * any RECTIFIED stream due?), and the accept that follows, on the same state
 * and timestamp, returns the same answer.
 */
bool
u_stereo_camera_decimator_would_accept(const struct u_stereo_camera_decimator *d, int64_t t_ns);


/*
 *
 * Rectify plan: should a source frame be rectified at all, and may it be
 * rectified straight into one stream's ring slot? Pure decision, so the
 * camera thread's gate is unit-tested (tests_stereo_camera).
 *
 */

//! One started RECTIFIED stream of the camera, as the plan sees it.
struct u_stereo_camera_rectify_want
{
	bool due;        //!< it will take THIS frame (visible, servable, its decimator would accept)
	uint32_t format; //!< the stream's format (xrt_stereo_camera_format values)
	uint32_t width;  //!< the stream's SBS width
	uint32_t height; //!< the stream's height
};

struct u_stereo_camera_rectify_plan
{
	bool rectify;       //!< run the rectifier on this frame for the streams
	uint32_t due_count; //!< wants with @ref u_stereo_camera_rectify_want::due
	int32_t direct;     //!< the want to rectify straight into, -1 = none (rectify into the scratch buffer)
};

/*!
 * @p gate false = today's rule: rectify whenever any RECTIFIED stream is
 * started. @p gate true: only when at least one is due on this frame.
 * @p direct: when exactly one want is due and its format and size equal the
 * rectifier's output (@p src_format, @p src_width x @p src_height: the
 * rectifier keeps the source's format and size), the plan names it, so its
 * ring slot can be the rectifier's destination and the per-stream copy goes.
 * Several due wants, a scaled stream or another format keep the copy.
 */
void
u_stereo_camera_rectify_plan_make(const struct u_stereo_camera_rectify_want *wants,
                                  uint32_t count,
                                  uint32_t src_format,
                                  uint32_t src_width,
                                  uint32_t src_height,
                                  bool gate,
                                  bool direct,
                                  struct u_stereo_camera_rectify_plan *out);


/*
 *
 * Source-rate meter: what the source ACTUALLY delivers, not what it advertises.
 *
 * A plug-in often cannot know its rate at enumerate time (the Leia SR tracking
 * camera advertised 30 Hz and ran 58-64 Hz). The service therefore measures
 * the first @ref U_STEREO_CAMERA_RATE_WINDOW frames after every open and
 * reports that as the descriptor's rate; until a window completes the rate is
 * the plug-in's own value, where 0 means "unknown".
 *
 */

#define U_STEREO_CAMERA_RATE_WINDOW 60                    //!< intervals per measurement
#define U_STEREO_CAMERA_RATE_GAP_NS (500ll * 1000 * 1000) //!< a longer gap restarts the window

struct u_stereo_camera_rate_meter
{
	int64_t first_ns;
	int64_t last_ns;
	uint32_t intervals;
	float rate; //!< last completed measurement, Hz; 0 = none yet
};

//! Forget the window in progress (a source re-open); keeps the last @ref rate.
void
u_stereo_camera_rate_meter_restart(struct u_stereo_camera_rate_meter *m);

/*!
 * Feed one frame's timestamp. A gap over @ref U_STEREO_CAMERA_RATE_GAP_NS (a
 * suspension) restarts the window rather than diluting it.
 * @return true exactly when this frame completed a window (@ref rate updated).
 */
bool
u_stereo_camera_rate_meter_push(struct u_stereo_camera_rate_meter *m, int64_t t_ns);


/*
 *
 * Plane layout + conversion (GRAY8 = 1, NV12 = 2, BGRA8 = 3; the
 * xrt_stereo_camera_format values).
 *
 */

struct u_stereo_camera_planes
{
	uint32_t plane_count;
	uint32_t pitch[2];
	uint64_t offset[2];
	uint64_t size; //!< bytes the whole image needs
};

/*!
 * Tight layout of a @p width x @p height image, pitches rounded up to 64 bytes
 * (GPU-upload and SIMD friendly). NV12 needs even width and height.
 * @return false on an unknown format or odd NV12 extent.
 */
bool
u_stereo_camera_layout(uint32_t format, uint32_t width, uint32_t height, struct u_stereo_camera_planes *out);

/*!
 * Convert one SBS image between formats. BT.601 full range (JPEG) for the
 * luma<->RGB legs; a GRAY8 source becomes NV12 with neutral (128) chroma.
 * @return false on an unsupported pair or bad arguments.
 */
bool
u_stereo_camera_convert(uint32_t src_format,
                        const uint8_t *const src_planes[2],
                        const uint32_t src_pitches[2],
                        uint32_t dst_format,
                        uint8_t *dst,
                        const struct u_stereo_camera_planes *dst_layout,
                        uint32_t width,
                        uint32_t height);


/*
 *
 * Resampling (spec v8 modes: a smaller stream is served from a larger source
 * mode; also the UVC source's split).
 *
 */

//! One 8-bit channel of a plane region: samples at base + y * pitch + x * step.
struct u_stereo_camera_chan
{
	const uint8_t *base;
	uint32_t pitch;
	uint32_t step;
	uint32_t w, h;
};

//! The writable counterpart of @ref u_stereo_camera_chan.
struct u_stereo_camera_dchan
{
	uint8_t *base;
	uint32_t pitch;
	uint32_t step;
	uint32_t w, h;
};

/*!
 * Resample one channel: an integer box pre-reduction (anti-aliasing) then
 * bilinear with pixel-centre mapping; same size = a copy.
 * @return false on a zero extent or allocation failure.
 */
bool
u_stereo_camera_resample(const struct u_stereo_camera_chan *s, const struct u_stereo_camera_dchan *d);

/*!
 * Rescale one SBS image of @p src_width x @p src_height to @p dst_width x
 * @p dst_height in the SAME @p format (GRAY8 / NV12 / BGRA8), each eye half
 * from its own half only (no bleed across the seam). @p dst_layout is the
 * layout of @p format at the destination size. The service only ever
 * downscales (spec v8 §5.5: a stream never gets a smaller mode scaled up).
 * @return false on bad arguments (odd NV12 sizes, unknown format).
 */
bool
u_stereo_camera_scale(uint32_t format,
                      const uint8_t *const src_planes[2],
                      const uint32_t src_pitches[2],
                      uint32_t src_width,
                      uint32_t src_height,
                      uint8_t *dst,
                      const struct u_stereo_camera_planes *dst_layout,
                      uint32_t dst_width,
                      uint32_t dst_height);

/*!
 * Rescale pinhole intrinsics given for a @p from_w x @p from_h image to a
 * @p to_w x @p to_h image of the same field of view, pixel-centre aware
 * (f' = f s, c' = (c + 1/2) s - 1/2). Distortion is unitless and unchanged.
 */
/*!
 * Spec v8 §5.5: the intrinsics of a MODE of @p to_w x @p to_h per eye from
 * those of the default mode (@p from_w x @p from_h). Every mode has the
 * default's horizontal field of view about the same optical axis; its vertical
 * extent may differ (a centred vertical crop or extension). So: scale by the
 * width ratio s = to_w / from_w on both axes (square pixels), keep the
 * principal point's offset from the frame centre (scaled), pixel-centre aware:
 *   f' = f s,  cx' = (cx + 1/2) s - 1/2,  cy' = (cy + 1/2 - from_h / 2) s + to_h / 2 - 1/2.
 * Distortion is unitless and unchanged.
 */
void
u_stereo_camera_mode_intrinsics(double fx,
                                double fy,
                                double cx,
                                double cy,
                                uint32_t from_w,
                                uint32_t from_h,
                                uint32_t to_w,
                                uint32_t to_h,
                                double out[4]);

/*!
 * Spec v8 §5.5: the centred rows of a @p src_w x @p src_h image (per eye) that,
 * scaled to @p dst_w x @p dst_h, keep square pixels: rows = dst_h * src_w /
 * dst_w, rounded to even, starting at an even row. Never letterbox, never
 * stretch.
 * @return false when the source has fewer rows than needed (it cannot serve
 * that aspect) or @p dst_w > @p src_w.
 */
bool
u_stereo_camera_fit_rows(
    uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h, uint32_t *out_y0, uint32_t *out_rows);

void
u_stereo_camera_scale_intrinsics(double fx,
                                 double fy,
                                 double cx,
                                 double cy,
                                 uint32_t from_w,
                                 uint32_t from_h,
                                 uint32_t to_w,
                                 uint32_t to_h,
                                 double out[4]);


/*
 *
 * Identity + probe helpers.
 *
 */

/*!
 * A per-(device, consumer) id: "dxrcam-" + 32 hex chars. Never the raw device
 * identity (fingerprinting, spec §7.5).
 *
 * R1: an unkeyed 128-bit FNV-1a pair over (device_identity, consumer). R3
 * keys it with a persisted per-user secret so ids cannot be recomputed from a
 * known serial.
 */
void
u_stereo_camera_persistent_id(const char *device_identity, const char *consumer, char out[64]);

/*!
 * Horizontal disparity (left x - right x, pixels, sub-pixel) of the region
 * [x0, x0+w) x [y0, y0+h) of the LEFT eye of a GRAY8 SBS image, by SAD block
 * matching over 0..@p max_disparity. Used by `displayxr-cli camera probe` and
 * the tests to check a fake source's known disparity.
 * @return false if the region does not fit.
 */
bool
u_stereo_camera_estimate_disparity(const uint8_t *gray,
                                   uint32_t pitch,
                                   uint32_t eye_width,
                                   uint32_t height,
                                   uint32_t x0,
                                   uint32_t y0,
                                   uint32_t w,
                                   uint32_t h,
                                   uint32_t max_disparity,
                                   float *out_disparity);

/*!
 * Two-dimensional version of @ref u_stereo_camera_estimate_disparity (R2):
 * SSD block matching over horizontal disparity 0..@p max_disparity AND a
 * vertical offset -@p max_dy..@p max_dy, sub-pixel on both axes. @p out_dy is
 * the row offset of the match in the RIGHT eye (right y - left y): the
 * vertical disparity a rectified pair must bring to ~0. Used by the
 * rectifier's tests and `displayxr-cli camera probe --rectified`.
 * @return false if the region (plus the dy search band) does not fit.
 */
bool
u_stereo_camera_estimate_offset(const uint8_t *gray,
                                uint32_t pitch,
                                uint32_t eye_width,
                                uint32_t height,
                                uint32_t x0,
                                uint32_t y0,
                                uint32_t w,
                                uint32_t h,
                                uint32_t max_disparity,
                                uint32_t max_dy,
                                float *out_dx,
                                float *out_dy);

/*!
 * One block's 2-D match, @ref u_stereo_camera_match_block.
 *
 * The edge flags are the point: a peak ON the search boundary is a clamp, not a
 * measurement (the R2 probe reported "d = 64, |dy| = 10.000" on the Leia SR
 * camera because both windows were too small). Callers must exclude and count
 * flagged blocks, never average them in.
 */
struct u_stereo_camera_block_match
{
	float dx;             //!< left x - right x, px, sub-pixel
	float dy;             //!< right y - left y, px, sub-pixel, SIGNED
	float ncc;            //!< peak zero-mean normalised cross-correlation, -1..1
	bool dx_at_edge;      //!< integer peak on the disparity window's bound
	bool dy_at_edge;      //!< integer peak on the vertical window's bound
	int32_t d_lo, d_hi;   //!< the disparity window actually searched (clipped by the image)
	int32_t dy_lo, dy_hi; //!< the vertical window actually searched (clipped by the image)
};

/*!
 * Zero-mean NCC block matching of the LEFT-eye block [x0, x0+w) x [y0, y0+h)
 * against the right eye over disparity -8..@p max_disparity and vertical offset
 * -@p max_dy..@p max_dy (both clipped to the image), with parabolic sub-pixel
 * refinement on each axis. Coarse pass on every second pixel of the block,
 * then a full-resolution pass around the coarse peak. NCC, unlike SSD, is
 * blind to the gain/offset differences of two real sensors, and its peak value
 * is a usable confidence: callers threshold it (the field reference used
 * 0.93).
 *
 * @return false if the block does not fit or is flat (no texture to match).
 */
bool
u_stereo_camera_match_block(const uint8_t *gray,
                            uint32_t pitch,
                            uint32_t eye_width,
                            uint32_t height,
                            uint32_t x0,
                            uint32_t y0,
                            uint32_t w,
                            uint32_t h,
                            uint32_t max_disparity,
                            uint32_t max_dy,
                            struct u_stereo_camera_block_match *out);

#ifdef __cplusplus
}
#endif
