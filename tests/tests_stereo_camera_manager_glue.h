// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The C fixture tests_stereo_camera_manager drives the real camera
 *         manager through (see tests_stereo_camera_manager_glue.c).
 */

#pragma once

#include "xrt/xrt_stereo_camera.h"
#include "xrt/xrt_plugin.h"
#include "util/u_stereo_uvc.h"
#include "xrt/xrt_share_link.h"

#ifdef __cplusplus
extern "C" {
#endif

struct scm_fixture;

//! A manager whose only source is the UVC source on @p cfg (use a "fake" config).
struct scm_fixture *
scm_create(const struct u_stereo_uvc_config *cfg);

void
scm_destroy(struct scm_fixture *f);

uint32_t
scm_count(struct scm_fixture *f);

xrt_result_t
scm_properties(struct scm_fixture *f, uint32_t index, struct xrt_stereo_camera_properties *out);

xrt_result_t
scm_calibration(struct scm_fixture *f, uint64_t camera_id, uint32_t output, struct xrt_stereo_camera_calibration *out);

xrt_result_t
scm_stream_create(struct scm_fixture *f, const struct xrt_stereo_camera_stream_request *req, uint64_t *out_id);

xrt_result_t
scm_stream_start(struct scm_fixture *f, uint64_t id);

//! Map the started stream's ring read-only (as a consumer does).
xrt_result_t
scm_stream_map(struct scm_fixture *f, uint64_t id, struct xrt_stereo_camera_stream_layout *out_layout);

//! @p out_slot points at the acquired frame's slot inside the mapped ring.
xrt_result_t
scm_acquire(struct scm_fixture *f,
            uint64_t id,
            bool *out_ready,
            struct xrt_stereo_camera_frame_info *out_frame,
            const uint8_t **out_slot);

xrt_result_t
scm_stats(struct scm_fixture *f, uint64_t id, struct xrt_stereo_camera_stream_stats *out);

xrt_result_t
scm_stream_destroy(struct scm_fixture *f, uint64_t id);

/*
 * #1961 re-enumeration: a manager over a FAKE display plug-in whose camera
 * list the test edits (no UVC camera, no background rescan).
 */

//! The fake plug-in now lists these cameras, in this order (its indices).
void
scm_fake_plugin_set(const char *const *identities, const char *const *names, uint32_t count);

//! Spec v5: the screen (monitor_id) each listed camera reports; reset to 0 by scm_fake_plugin_set.
void
scm_fake_plugin_set_monitors(const uint64_t *monitor_ids, uint32_t count);

//! Spec v7: the xrt_plugin_stereo_camera_frame_orientation each listed camera
//! writes (0 = the field is not written, like an older plug-in); reset by
//! scm_fake_plugin_set.
void
scm_fake_plugin_set_orientations(const uint32_t *plugin_values, uint32_t count);

uint32_t
scm_fake_plugin_enumerate_calls(void);

/*!
 * Hold the fake plug-in's wait_frame: while held, a camera thread that calls it
 * stays inside it (the manager lock released, as around any wait) until released
 * (or 5 s). A test can then change the world under an in-flight wait.
 */
void
scm_fake_plugin_hold_wait(bool hold);

//! Is a camera thread inside the fake plug-in's wait_frame now?
bool
scm_fake_plugin_in_wait(void);

//! wait_frame calls that returned, and sources closed, since the process started.
uint32_t
scm_fake_plugin_waits_done(void);
uint32_t
scm_fake_plugin_closes(void);

struct scm_fixture *
scm_create_fake_plugin(void);

//! Same, with the developer override forced: > 0 on, < 0 off, 0 = from the env.
struct scm_fixture *
scm_create_fake_plugin_ex(int32_t dev_override);

/*
 * A2 front-camera rule (option R): the platform flag that makes a
 * USER_FACING camera (the fake plug-in's cameras are) need a live weave, and
 * a second connection of the fixture's app that is / is not weaving.
 * scm_set_front_rule(false) clears the platform hooks again.
 */
void
scm_set_front_rule(bool enabled);

void
scm_set_live_weave(struct scm_fixture *f, bool live);

/*
 * The second connection of the fixture's app is (or is not) a weave
 * present-owner that has not submitted a weave yet, and the platform says
 * the app is (or is not) on top. Call after scm_set_front_rule(true).
 */
void
scm_set_present_owner(struct scm_fixture *f, bool present_owner, bool foreground);

/*
 * ADR-043 Amendment 5: a fake display plug-in with NO camera slots that only
 * DECLARES the cameras its display owns (get_claimed_cameras), next to the
 * UVC source on @p cfg (a "fake" config; the synthetic device's id is
 * "dxr-fake-uvc"). Background rescan off.
 */
struct scm_fixture *
scm_create_claiming_plugin(const struct u_stereo_uvc_config *cfg);

//! The ids the claiming plug-in declares from now on.
void
scm_fake_claims_set(const char *const *ids, uint32_t count);

//! Forced re-enumeration; true if the camera set changed.
bool
scm_rescan(struct scm_fixture *f);

//! Drain one queued event of the fixture's connection.
bool
scm_poll_event(struct scm_fixture *f, struct xrt_stereo_camera_event *out);

xrt_result_t
scm_set_sharing(struct scm_fixture *f, bool enabled);

/*
 * ADR-061 app share: a manager over the fake plug-in (its camera list from
 * scm_fake_plugin_set) with app entries, fake app connections in the server's
 * connection table, a scripted share prompt and an optional fake share tap.
 */
struct scm_app_options
{
	int32_t dev;         //!< DXR_APP_SHARE_DEV: > 0 on, < 0 off
	int32_t fake;        //!< DXR_APP_SHARE_FAKE: > 0 on, < 0 off
	int32_t linger_ms;   //!< 0 = 10 s
	int32_t prompt_mode; //!< 1 = always, 2 = per-app-run
	bool consumer_sees_apps; //!< the consumer enabled XR_DXR_app_share
	int32_t fake_link;       //!< DXR_APP_SHARE_FAKE=link: > 0 on, < 0 off (0 = off here)
};

struct scm_fixture *
scm_create_apps(const struct scm_app_options *o);

//! The consumer connection's internal XR_DXR_app_share flag.
void
scm_set_consumer_sees_apps(struct scm_fixture *f, bool on);

//! A connection with a session + compositor in server slot @p slot (1..).
void
scm_app_connect(struct scm_fixture *f, uint32_t slot, uint32_t client_id, long pid, const char *name, uint32_t cls,
                bool opted_out);

//! The connection in @p slot loses its session (and goes away).
void
scm_app_disconnect(struct scm_fixture *f, uint32_t slot);

//! What the service does at session teardown, before the compositor goes.
void
scm_app_session_ending(struct scm_fixture *f, uint32_t slot);

bool
scm_rescan_apps(struct scm_fixture *f);

xrt_result_t
scm_app_source(struct scm_fixture *f, uint64_t camera_id, struct xrt_app_share_source_info *out);

//! The app metadata of the last scm_acquire'd frame.
struct xrt_app_share_frame_info
scm_last_app(struct scm_fixture *f);

//! The scripted share prompt's answer; returns how often it was shown so far.
void
scm_set_share_answer(int answer);
int
scm_share_prompts(void);

//! A fake share tap (platform hooks): AVAILABLE, frames from the synthetic pattern. false clears.
void
scm_set_tap(bool enabled);
int
scm_tap_attached(void); //!< currently attached taps

//! Release-hook calls of the fake tap. The hook takes the manager lock itself
//! (through a status read), so a call made WITH the lock held deadlocks the test.
int
scm_tap_releases(void);

//! What the service calls when a session is created / begun / ended.
void
scm_apps_changed(struct scm_fixture *f);

/*
 * ADR-061 arm 2: in-process service links, driven through their IPC handlers
 * (service_link_*) on a sessionless connection in server slot @p slot.
 */

//! A sessionless connection (an in-process app's service link) in slot @p slot.
void
scm_link_connect(struct scm_fixture *f, uint32_t slot, uint32_t client_id, long pid, uint32_t cls);

xrt_result_t
scm_link_register(struct scm_fixture *f, uint32_t slot, const struct xrt_share_link_registration *reg);

xrt_result_t
scm_link_poll(struct scm_fixture *f, uint32_t slot, struct xrt_share_link_poll *out);

//! A ring with one stand-in texture handle per slot (the fake importer closes them).
xrt_result_t
scm_link_publish_ring(struct scm_fixture *f, uint32_t slot, const struct xrt_share_link_ring_desc *desc);

//! Same, with exactly @p texture_count handles (to exercise the n == slot_count rule).
xrt_result_t
scm_link_publish_ring_n(struct scm_fixture *f,
                        uint32_t slot,
                        const struct xrt_share_link_ring_desc *desc,
                        uint32_t texture_count);

//! A stand-in fence handle for ring @p generation.
xrt_result_t
scm_link_publish_fence(struct scm_fixture *f, uint32_t slot, uint32_t generation);

//! Register in @p slot as connection @p client_id (table-capacity tests).
void
scm_link_register_as(struct scm_fixture *f,
                     uint32_t slot,
                     uint32_t client_id,
                     const struct xrt_share_link_registration *reg,
                     xrt_result_t *out);

//! The fake importer refuses every ring from now on (it still closes the handles).
void
scm_set_link_import_fails(bool fails);

uint32_t
scm_link_last_import_texture_count(void);
bool
scm_link_last_import_had_fence(void);

//! Install an incomplete share_link_* table (import + convert, no unimport).
void
scm_set_link_partial_hooks(void);

xrt_result_t
scm_link_frame_ready(struct scm_fixture *f,
                     uint32_t slot,
                     const struct xrt_share_link_frame *frame,
                     struct xrt_share_link_poll *out);

//! The link's connection closes (what the service does at client teardown).
void
scm_link_disconnect(struct scm_fixture *f, uint32_t slot);

/*!
 * A fake ring importer (the share_link_* platform hooks): frames come from the
 * synthetic pattern at the stream extent, metadata from the frame_ready.
 * @p service_luid: the adapter the service "publishes" (NULL = unknown).
 * false clears the platform hooks.
 */
void
scm_set_link_importer(bool enabled, const uint8_t *service_luid);

int
scm_link_imports(void); //!< successful imports so far
int
scm_link_live_imports(void); //!< imports not yet unimported
uint32_t
scm_link_last_import_generation(void);
uint32_t
scm_link_last_import_slot_width(void);

uint32_t
scm_stop_all(void);

bool
scm_status(uint32_t *out_share_streams, char *out_shares, size_t cap);

//! DXR_STEREO_CAMERA_REFINE_OFFTHREAD as the service reads it (default on; 0 = the kill switch).
bool
scm_refine_offthread(void);

//! Rectify work so far, over every camera: frames the camera threads rectified, samples the
//! refinement workers measured, and of those the ones a worker rectified itself
//! (DXR_STEREO_CAMERA_REFINE_OFFTHREAD). false = no manager.
bool
scm_rectify_counts(uint64_t *out_frame_rectifies, uint64_t *out_refine_measures, uint64_t *out_worker_remaps);


/*
 * Spec v8: a fake plug-in with modes, controls, a capture result and stills.
 * One camera, GRAY8, natively rectified and calibrated (a parallel pinhole at
 * 320x240: fx 200, principal point (159.5, 119.5), baseline 50 mm). It lists
 * modes 320x240 (default, STREAM + STILL), 160x120 (STREAM), 640x480 (STREAM
 * + STILL), 640x360 (a centred 16:9 cut: kept), 640x120 (relative height
 * 0.25: dropped) and 1280x720 (16:9, wider than any 4:3 mode). Frames are delivered every 5 ms at the running mode's
 * size; each row encodes its position: left half 20 + 100 y / (h - 1), right half that + 120. A still is a GRAY8 pair
 * at the asked size: left 60, right 180.
 */

struct scm_v8_state
{
	uint32_t set_mode_calls;
	uint32_t last_mode_index; //!< plug-in index of the last successful set_mode
	uint32_t controls_calls;
	struct xrt_plugin_stereo_camera_controls last_controls;
	uint32_t still_requests;
	uint32_t last_still_w, last_still_h;
};

struct scm_fixture *
scm_create_v8_plugin(void);

//! The fake's extrinsic rotation about +y, degrees (OpenCV x_R = R x_L + T); read at camera
//! enumeration, so set it BEFORE scm_create_v8_plugin(). Not reset by create: set it back to 0.
void
scm_v8_set_yaw(double deg);

//! Frame motion: the v8 fake's frames become a horizontal ramp per eye (value
//! = round(0.75 x), both eyes alike) instead of the row code. Not reset by create.
void
scm_v8_set_ramp(bool ramp);

//! Frame motion: whether the v8 fake fills stereo_camera_get_frame_motion (read
//! at scm_create_v8_plugin) and what it reports for every frame (NULL = flags 0).
//! Not reset by create: set it back to (false, NULL).
void
scm_v8_set_motion(bool slot, const struct xrt_plugin_stereo_camera_frame_motion *motion);

//! How often the manager asked the v8 fake for a frame's motion since its create.
uint32_t
scm_v8_motion_calls(void);

//! The frame-motion switch the next fixture is created with: > 0 on, < 0 off,
//! 0 = on (the fixtures never read the environment's switch).
void
scm_set_frame_motion_switch(int32_t value);

//! The manager status' frame-motion counters (corrected, rejected).
bool
scm_frame_motion_counts(uint64_t *out_corrected, uint64_t *out_rejected);

//! The fake's calibration options, read at camera enumeration, so set them BEFORE
//! scm_create_v8_plugin(); not reset by create (set them back to false, false):
//! @p service_rectified drops NATIVELY_RECTIFIED (the service builds a rectifier),
//! @p gen_slot fills stereo_camera_get_calibration_generation.
void
scm_v8_set_calib_options(bool service_rectified, bool gen_slot);

//! The fake's baseline from now on (mm, |T|), and whether its calibration generation moves.
void
scm_v8_set_calibration(double baseline_mm, bool bump_generation);

//! The fake's calibration source from now on (xrt_plugin_stereo_camera_calibration::source;
//! FACTORY by default). @p legacy = a plug-in built before the field: it never writes it (the
//! runtime's zero fill stays). Not reset by create: set it back to (FACTORY, false). A change
//! reaches a running service only with a generation move (scm_v8_set_calibration(..., true)).
void
scm_v8_set_calib_source(uint32_t source, bool legacy);

//! How often the service read the fake's calibration generation.
uint32_t
scm_v8_calib_gen_reads(void);

//! Spec v8 §5.9: ipc_handle_stereo_camera_get_refinement.
xrt_result_t
scm_refinement(struct scm_fixture *f, uint64_t camera_id, struct xrt_stereo_camera_refinement *out);

//! The fake refuses every set_mode to a mode other than 0 from now on.
void
scm_v8_refuse_modes(bool refuse);

//! A copy of what the fake plug-in saw.
void
scm_v8_get_state(struct scm_v8_state *out);

xrt_result_t
scm_calibration_mode(struct scm_fixture *f,
                     uint64_t camera_id,
                     uint32_t output,
                     uint32_t eye_w,
                     uint32_t eye_h,
                     struct xrt_stereo_camera_calibration *out);

xrt_result_t
scm_modes(struct scm_fixture *f, uint64_t camera_id, struct xrt_stereo_camera_mode_list *out);

xrt_result_t
scm_control_caps(struct scm_fixture *f, uint64_t camera_id, struct xrt_stereo_camera_control_caps *out);

xrt_result_t
scm_set_controls(struct scm_fixture *f, uint64_t stream_id, const struct xrt_stereo_camera_controls *c);

xrt_result_t
scm_release_controls(struct scm_fixture *f, uint64_t stream_id);

//! The capture state of the last scm_acquire'd frame.
struct xrt_stereo_camera_capture_result
scm_last_result(struct scm_fixture *f);

xrt_result_t
scm_stream_stop(struct scm_fixture *f, uint64_t id);

xrt_result_t
scm_request_still(struct scm_fixture *f,
                  uint64_t stream_id,
                  const struct xrt_stereo_camera_still_request *req,
                  uint64_t *out_request_id);

/*!
 * Acquire the still and copy its pixels (read-only mapping, as a consumer
 * does) into @p out_pixels (up to @p cap bytes).
 */
xrt_result_t
scm_acquire_still(struct scm_fixture *f,
                  uint64_t stream_id,
                  uint64_t request_id,
                  struct xrt_stereo_camera_still_info *out_info,
                  uint8_t *out_pixels,
                  size_t cap);

xrt_result_t
scm_release_still(struct scm_fixture *f, uint64_t stream_id, uint64_t request_id);

//! The OS session lock (every stream's frames withheld while locked).
void
scm_set_session_locked(bool locked);


/*
 * Spec v9 §5.10: a fake GPU-frame source (hardware-free). One colour camera
 * (NV12, CALIBRATED + NATIVELY_RECTIFIED with the v8 fake's 320x240 pinhole),
 * modes 320x240 (default), 320x180 (a centred 16:9 cut) and 640x480. Frames
 * every frame_ms. Each eye is a static pattern in the PUBLISHED orientation:
 * Y = (7 x + 13 y + 90 eye) & 255 (UV 128). In CPU delivery it emits NV12
 * SBS frames; in GPU delivery (after set_delivery(GPU)) frames of format
 * GPU_PAIR whose buffers are opaque handles: one buffer per eye, picked from
 * a per-set pool of free buffers (never one still out), holding the eye
 * before the turn inside a margin (x 8, y 4). The fake checks the §9c rules
 * itself (see scm_gpu_stats). Fences and buffer references go through fake
 * manager ops (no fd is ever real). Default budget (max_frames_out) 16.
 */
struct scm_gpu_options
{
	bool cam_flags_set;
	uint32_t cam_flags; //!< default CALIBRATED | NATIVELY_RECTIFIED
	bool gpu_flags_set;
	uint32_t gpu_flags;      //!< default GPU_PAIRS
	uint32_t max_frames_out; //!< 0 = 8
	bool no_slots;           //!< the iface's struct_size ends before the §9c slots
	int32_t kill_switch;     //!< 0 / > 0 on, < 0 off
	bool no_platform;        //!< the manager ops say "no hardware buffers"
	uint32_t rotation;       //!< eye_rotation the fake reports
	bool fences;             //!< acquire fences on every frame (signalled at once ...)
	uint32_t acquire_fence_ms; //!< ... or this long after the take
	bool refuse_delivery;    //!< set_delivery(GPU) fails
	uint32_t frame_ms;       //!< 0 = 5
	bool front_rule;         //!< USER_FACING + the presenting rule (scm_set_live_weave)
	//! After a NEW_BUFFER_SET in GPU delivery, the next take is a late capture of the
	//! set just retired (the one in-flight frame §5.10.7 rule 2 allows for).
	bool late_frame;
	//! §5.10.5: caps + every frame say CPU_MAPPABLE; the manager ops lock buffers.
	bool mappable;
	bool lock_fails; //!< every buffer_lock fails
	//! Both deliveries show a smooth random texture (the refinement can match it), the
	//! right eye lowered by textured_dy (fraction of the eye height) instead of the ramp.
	bool textured;
	double textured_dy;
	/*!
	 * The test drives the source: wait_frame emits a frame only for each one
	 * scm_gpu_step releases (and otherwise times out within 10 ms), stamped a
	 * whole frame_ms after the last whatever the scheduling. Case outcomes then
	 * depend on frame counts, never on how fast this host runs the threads.
	 */
	bool stepped;
};

struct scm_gpu_stats
{
	uint32_t opens, closes, set_delivery_calls, new_set_calls, set_mode_calls;
	uint32_t delivery; //!< 0 CPU, 1 GPU
	uint64_t set;      //!< the current buffer set
	uint32_t run_w, run_h;
	uint64_t emitted; //!< WAIT_OK frames (either delivery)
	uint64_t gpu_emitted, takes, releases;
	uint32_t out, max_out_seen;
	// Violations of §9c the fake saw (each must stay 0).
	uint32_t double_releases, unknown_releases, close_with_out, held_written, starved, take_without_wait;
	uint32_t out_over_budget; //!< takes beyond max_frames_out
	uint32_t late_frames;     //!< late captures of a retired set handed out (late_frame)
	//! Late captures still out at the source's next wait (= published to a stream).
	uint32_t late_held_past_wait;
	uint64_t late_sequence; //!< the late capture's frame sequence (= the client's frameIndex)
	// §5.10.5 CPU reads through the manager's buffer_lock / buffer_unlock.
	uint32_t locks, unlocks, lock_failures, locked_now, max_locked;
	uint32_t locks_on_camera_thread; //!< locks taken on the thread that waits the source
	uint32_t lock_not_out;           //!< locks of a buffer the source has back (must stay 0)
	uint32_t locked_before_fence;    //!< locks before the frame's acquire fences signalled (must stay 0)
	uint32_t unlock_not_locked;      //!< must stay 0
	uint32_t released_while_locked;  //!< frames given back while a CPU read held them (must stay 0)
};

//! A manager over the GPU fake. Two connections (client 0 = subject "app-a", 1 = "app-b").
struct scm_fixture *
scm_create_gpu(const struct scm_gpu_options *o);

void
scm_gpu_get_stats(struct scm_gpu_stats *out);

/*!
 * stepped: release @p n frames and wait (up to @p timeout_ms) until the camera
 * thread has emitted them and come back to wait_frame — every take, publish and
 * return of those frames is done when this returns true.
 */
bool
scm_gpu_step(uint32_t n, int32_t timeout_ms);

//! Writes into buffer set @p set so far, and the time of the last.
uint64_t
scm_gpu_set_writes(uint64_t set, int64_t *out_last_ns);

//! The Y samples of fake buffer @p buffer (its whole extent, row-major).
bool
scm_gpu_buffer_y(const void *buffer, uint32_t *out_w, uint32_t *out_h, uint8_t *out, size_t cap);

//! The published pattern (what both deliveries encode).
uint8_t
scm_gpu_pattern(uint32_t eye, uint32_t x, uint32_t y);

//! Fake fences: a new one (the caller's), signal one; the stats of every fake fd.
int
scm_gpu_fence_new(bool signalled);
void
scm_gpu_fence_signal(int fd);
struct scm_fence_stats
{
	uint32_t created, closed, double_closed, unknown_closed, open;
};
void
scm_gpu_fence_stats(struct scm_fence_stats *out);
bool
scm_gpu_fence_is_open(int fd);

//! Is the GPU frame of @p frame_index (the fake's wait sequence) still out of the fake?
bool
scm_gpu_frame_out(uint64_t frame_index);

//! The manager's buffer references taken through the ops and not dropped yet.
int32_t
scm_gpu_buffer_refs(void);

/*
 * Per-connection drivers (client 0 is the fixture's own connection, so
 * scm_stream_map / scm_acquire read its rings).
 */
xrt_result_t
scm_c_stream_create(struct scm_fixture *f,
                    int client,
                    const struct xrt_stereo_camera_stream_request *req,
                    uint64_t *out_id);
xrt_result_t
scm_c_stream_start(struct scm_fixture *f, int client, uint64_t id);
xrt_result_t
scm_c_stream_stop(struct scm_fixture *f, int client, uint64_t id);
xrt_result_t
scm_c_stream_destroy(struct scm_fixture *f, int client, uint64_t id);
//! The connection closes (what the service does at client teardown).
void
scm_c_disconnect(struct scm_fixture *f, int client);
//! The stream's layout and how many section handles it got.
xrt_result_t
scm_c_layout(struct scm_fixture *f,
             int client,
             uint64_t id,
             struct xrt_stereo_camera_stream_layout *out,
             uint32_t *out_section_count);
xrt_result_t
scm_c_wake(struct scm_fixture *f, int client, uint64_t id, uint32_t *out_count);
//! Drain the stream's wake handle: how many signals were pending (0 = none since the last drain).
uint32_t
scm_c_wake_drain(struct scm_fixture *f, int client, uint64_t id);
//! The ring acquire (ipc_handle_stereo_camera_acquire) with no mapping.
xrt_result_t
scm_c_ring_acquire(
    struct scm_fixture *f, int client, uint64_t id, bool *out_ready, struct xrt_stereo_camera_frame_info *out_frame);
xrt_result_t
scm_c_gpu_acquire(struct scm_fixture *f,
                  int client,
                  uint64_t id,
                  bool *out_ready,
                  struct xrt_stereo_camera_frame_info *out_frame,
                  struct xrt_stereo_camera_gpu_frame_info *out_gpu,
                  void *out_buffers[2],
                  uint32_t *out_buffer_count);
xrt_result_t
scm_c_gpu_fences(struct scm_fixture *f,
                 int client,
                 uint64_t id,
                 uint64_t frame_index,
                 uint32_t *out_mask,
                 int out_fds[2],
                 uint32_t *out_count);
//! Always consumes @p fd (the manager closes it or queues it).
xrt_result_t
scm_c_gpu_release(struct scm_fixture *f, int client, uint64_t id, uint64_t frame_index, int fd);
bool
scm_c_poll_event(struct scm_fixture *f, int client, struct xrt_stereo_camera_event *out);
xrt_result_t
scm_c_properties(struct scm_fixture *f, int client, uint32_t index, struct xrt_stereo_camera_properties *out);

#ifdef __cplusplus
}
#endif
