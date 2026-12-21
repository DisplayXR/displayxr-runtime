// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_stereo_camera (ADR-043) client-side IPC calls (see
 *         ipc_client_stereo_camera.h).
 * @ingroup ipc_client
 */

#include "xrt/xrt_config_os.h"

#include "util/u_misc.h"
#include "util/u_handles.h"
#include "os/os_threading.h"

#include "shared/ipc_protocol.h"
#include "shared/ipc_shmem.h"
#include "client/ipc_client.h"
#include "client/ipc_client_connection.h"
#include "client/ipc_client_stereo_camera.h"
#include "ipc_client_generated.h"

#include <stdlib.h>
#include <string.h>
#ifndef XRT_OS_WINDOWS
#include <unistd.h>
#endif

xrt_result_t
ipc_client_stereo_camera_count(struct ipc_connection *ipc_c, uint32_t *out_count)
{
	*out_count = 0;
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_count(ipc_c, out_count);
}

xrt_result_t
ipc_client_stereo_camera_get_properties(struct ipc_connection *ipc_c,
                                        uint32_t index,
                                        struct xrt_stereo_camera_properties *out_props)
{
	U_ZERO(out_props);
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	xrt_result_t xret = ipc_call_stereo_camera_get_properties(ipc_c, index, out_props);
	out_props->persistent_id[sizeof(out_props->persistent_id) - 1] = '\0';
	out_props->display_name[sizeof(out_props->display_name) - 1] = '\0';
	out_props->platform_device_hint[sizeof(out_props->platform_device_hint) - 1] = '\0';
	return xret;
}

xrt_result_t
ipc_client_stereo_camera_get_calibration_mode(struct ipc_connection *ipc_c,
                                              uint64_t camera_id,
                                              uint32_t output,
                                              uint32_t eye_width,
                                              uint32_t eye_height,
                                              struct xrt_stereo_camera_calibration *out_calib)
{
	U_ZERO(out_calib);
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_get_calibration(ipc_c, camera_id, output, eye_width, eye_height, out_calib);
}

xrt_result_t
ipc_client_stereo_camera_get_refinement(struct ipc_connection *ipc_c,
                                        uint64_t camera_id,
                                        struct xrt_stereo_camera_refinement *out_refinement)
{
	U_ZERO(out_refinement);
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_get_refinement(ipc_c, camera_id, out_refinement);
}

xrt_result_t
ipc_client_stereo_camera_get_calibration(struct ipc_connection *ipc_c,
                                         uint64_t camera_id,
                                         uint32_t output,
                                         struct xrt_stereo_camera_calibration *out_calib)
{
	return ipc_client_stereo_camera_get_calibration_mode(ipc_c, camera_id, output, 0, 0, out_calib);
}

xrt_result_t
ipc_client_stereo_camera_stream_create(struct ipc_connection *ipc_c,
                                       const struct xrt_stereo_camera_stream_request *req,
                                       uint64_t *out_stream_id)
{
	*out_stream_id = 0;
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_stream_create(ipc_c, req, out_stream_id);
}

xrt_result_t
ipc_client_stereo_camera_stream_destroy(struct ipc_connection *ipc_c, uint64_t stream_id)
{
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_stream_destroy(ipc_c, stream_id);
}

xrt_result_t
ipc_client_stereo_camera_stream_start(struct ipc_connection *ipc_c, uint64_t stream_id)
{
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_stream_start(ipc_c, stream_id);
}

xrt_result_t
ipc_client_stereo_camera_stream_stop(struct ipc_connection *ipc_c, uint64_t stream_id)
{
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_stream_stop(ipc_c, stream_id);
}

xrt_result_t
ipc_client_stereo_camera_stream_get_transport(struct ipc_connection *ipc_c,
                                              uint64_t stream_id,
                                              struct xrt_stereo_camera_stream_layout *out_layout,
                                              xrt_shmem_handle_t *out_section,
                                              xrt_graphics_sync_handle_t *out_wake)
{
	U_ZERO(out_layout);
	*out_section = XRT_SHMEM_HANDLE_INVALID;
	*out_wake = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	xrt_shmem_handle_t section = XRT_SHMEM_HANDLE_INVALID;
	xrt_result_t xret = ipc_call_stereo_camera_stream_get_section(ipc_c, stream_id, out_layout, &section, 1);
	if (xret != XRT_SUCCESS) {
		return xret;
	}
	xrt_graphics_sync_handle_t wake = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	xret = ipc_call_stereo_camera_stream_get_wake(ipc_c, stream_id, &wake, 1);
	if (xret != XRT_SUCCESS) {
		// The section crossed; do not leak it.
		void *none = NULL;
		ipc_shmem_destroy(&section, &none, 0);
		return xret;
	}
	*out_section = section;
	*out_wake = wake;
	return XRT_SUCCESS;
}

xrt_result_t
ipc_client_stereo_camera_acquire_ex(struct ipc_connection *ipc_c,
                                    uint64_t stream_id,
                                    bool *out_ready,
                                    struct xrt_stereo_camera_frame_info *out_frame,
                                    struct xrt_app_share_frame_info *out_app,
                                    struct xrt_stereo_camera_capture_result *out_result)
{
	*out_ready = false;
	U_ZERO(out_frame);
	struct xrt_app_share_frame_info app = {0};
	struct xrt_stereo_camera_capture_result res = {0};
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	xrt_result_t xret = ipc_call_stereo_camera_acquire(ipc_c, stream_id, out_ready, out_frame, &app, &res);
	if (out_app != NULL) {
		*out_app = app;
	}
	if (out_result != NULL) {
		*out_result = res;
	}
	return xret;
}

xrt_result_t
ipc_client_stereo_camera_acquire(struct ipc_connection *ipc_c,
                                 uint64_t stream_id,
                                 bool *out_ready,
                                 struct xrt_stereo_camera_frame_info *out_frame,
                                 struct xrt_app_share_frame_info *out_app)
{
	return ipc_client_stereo_camera_acquire_ex(ipc_c, stream_id, out_ready, out_frame, out_app, NULL);
}

xrt_result_t
ipc_client_stereo_camera_get_app_source(struct ipc_connection *ipc_c,
                                        uint64_t camera_id,
                                        struct xrt_app_share_source_info *out_info)
{
	U_ZERO(out_info);
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	xrt_result_t xret = ipc_call_stereo_camera_get_app_source(ipc_c, camera_id, out_info);
	out_info->executable_name[sizeof(out_info->executable_name) - 1] = '\0';
	out_info->application_name[sizeof(out_info->application_name) - 1] = '\0';
	return xret;
}

xrt_result_t
ipc_client_stereo_camera_stats(struct ipc_connection *ipc_c,
                               uint64_t stream_id,
                               struct xrt_stereo_camera_stream_stats *out_stats)
{
	U_ZERO(out_stats);
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_stream_stats(ipc_c, stream_id, out_stats);
}

xrt_result_t
ipc_client_stereo_camera_poll_event(struct ipc_connection *ipc_c,
                                    bool *out_has,
                                    struct xrt_stereo_camera_event *out_event)
{
	*out_has = false;
	U_ZERO(out_event);
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_poll_event(ipc_c, out_has, out_event);
}

xrt_result_t
ipc_client_stereo_camera_control(struct ipc_connection *ipc_c, uint32_t op, uint32_t arg, uint32_t *out_value)
{
	*out_value = 0;
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_control(ipc_c, op, arg, out_value);
}

xrt_result_t
ipc_client_stereo_camera_get_modes(struct ipc_connection *ipc_c,
                                   uint64_t camera_id,
                                   struct xrt_stereo_camera_mode_list *out_modes)
{
	U_ZERO(out_modes);
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	xrt_result_t xret = ipc_call_stereo_camera_get_modes(ipc_c, camera_id, out_modes);
	if (out_modes->count > XRT_STEREO_CAMERA_MAX_MODES) {
		out_modes->count = XRT_STEREO_CAMERA_MAX_MODES;
	}
	return xret;
}

xrt_result_t
ipc_client_stereo_camera_get_control_caps(struct ipc_connection *ipc_c,
                                          uint64_t camera_id,
                                          struct xrt_stereo_camera_control_caps *out_caps)
{
	U_ZERO(out_caps);
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_get_control_caps(ipc_c, camera_id, out_caps);
}

xrt_result_t
ipc_client_stereo_camera_set_controls(struct ipc_connection *ipc_c,
                                      uint64_t stream_id,
                                      const struct xrt_stereo_camera_controls *controls)
{
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_set_controls(ipc_c, stream_id, controls);
}

xrt_result_t
ipc_client_stereo_camera_release_controls(struct ipc_connection *ipc_c, uint64_t stream_id)
{
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_release_controls(ipc_c, stream_id);
}

xrt_result_t
ipc_client_stereo_camera_request_still(struct ipc_connection *ipc_c,
                                       uint64_t stream_id,
                                       const struct xrt_stereo_camera_still_request *req,
                                       uint64_t *out_request_id)
{
	*out_request_id = 0;
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_request_still(ipc_c, stream_id, req, out_request_id);
}

xrt_result_t
ipc_client_stereo_camera_acquire_still(struct ipc_connection *ipc_c,
                                       uint64_t stream_id,
                                       uint64_t request_id,
                                       struct xrt_stereo_camera_still_info *out_info,
                                       xrt_shmem_handle_t *out_section)
{
	U_ZERO(out_info);
	*out_section = XRT_SHMEM_HANDLE_INVALID;
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	xrt_shmem_handle_t section = XRT_SHMEM_HANDLE_INVALID;
	xrt_result_t xret = ipc_call_stereo_camera_acquire_still(ipc_c, stream_id, request_id, out_info, &section, 1);
	if (xret == XRT_SUCCESS) {
		*out_section = section;
	}
	return xret;
}

xrt_result_t
ipc_client_stereo_camera_release_still(struct ipc_connection *ipc_c, uint64_t stream_id, uint64_t request_id)
{
	if (ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_release_still(ipc_c, stream_id, request_id);
}


/*
 *
 * xrt_stereo_camera_client aspect.
 *
 */

/*
 * Spec v9 §5.10.3: the client library receives each hardware buffer once per
 * stream per buffer set and keeps it here, keyed (stream, set, index). An
 * entry a held frame uses is never dropped; a stream's entries go at its
 * destroy, every entry at instance destroy.
 */
#define SCAM_CACHE_MAX 64
#define SCAM_HELD_MAX 16

struct scam_cache_entry
{
	bool used;
	uint64_t stream_id;
	uint64_t set;
	uint32_t index;
	xrt_graphics_buffer_handle_t buffer; //!< our reference
};

//! A frame the app holds, as far as this library knows (released / reclaimed = gone).
struct scam_held
{
	bool used;
	uint64_t stream_id;
	uint64_t frame_index;
	uint64_t set;
};

struct ipc_stereo_camera_client
{
	struct xrt_stereo_camera_client base;
	struct ipc_connection *ipc_c;
	struct os_mutex lock;
	struct scam_cache_entry cache[SCAM_CACHE_MAX];
	struct scam_held held[SCAM_HELD_MAX];
	uint32_t held_next;
};

static inline struct ipc_connection *
conn(struct xrt_stereo_camera_client *c)
{
	return ((struct ipc_stereo_camera_client *)c)->ipc_c;
}

static xrt_result_t
c_count(struct xrt_stereo_camera_client *c, uint32_t *out_count)
{
	return ipc_client_stereo_camera_count(conn(c), out_count);
}

static xrt_result_t
c_get_properties(struct xrt_stereo_camera_client *c, uint32_t index, struct xrt_stereo_camera_properties *out)
{
	return ipc_client_stereo_camera_get_properties(conn(c), index, out);
}

static xrt_result_t
c_get_calibration(struct xrt_stereo_camera_client *c,
                  uint64_t camera_id,
                  uint32_t output,
                  uint32_t eye_width,
                  uint32_t eye_height,
                  struct xrt_stereo_camera_calibration *out)
{
	return ipc_client_stereo_camera_get_calibration_mode(conn(c), camera_id, output, eye_width, eye_height, out);
}

static xrt_result_t
c_stream_create(struct xrt_stereo_camera_client *c,
                const struct xrt_stereo_camera_stream_request *req,
                uint64_t *out_stream_id)
{
	return ipc_client_stereo_camera_stream_create(conn(c), req, out_stream_id);
}

static void
cache_drop_stream(struct ipc_stereo_camera_client *ic, uint64_t stream_id);

static xrt_result_t
c_stream_destroy(struct xrt_stereo_camera_client *c, uint64_t stream_id)
{
	xrt_result_t xret = ipc_client_stereo_camera_stream_destroy(conn(c), stream_id);
	// Spec v9 §5.10.3: the stream's buffers end with it (the service reclaimed its frames).
	cache_drop_stream((struct ipc_stereo_camera_client *)c, stream_id);
	return xret;
}

static xrt_result_t
c_stream_start(struct xrt_stereo_camera_client *c, uint64_t stream_id)
{
	return ipc_client_stereo_camera_stream_start(conn(c), stream_id);
}

static xrt_result_t
c_stream_stop(struct xrt_stereo_camera_client *c, uint64_t stream_id)
{
	return ipc_client_stereo_camera_stream_stop(conn(c), stream_id);
}

static xrt_result_t
c_stream_get_transport(struct xrt_stereo_camera_client *c,
                       uint64_t stream_id,
                       struct xrt_stereo_camera_stream_layout *out_layout,
                       xrt_shmem_handle_t *out_section,
                       xrt_graphics_sync_handle_t *out_wake)
{
	return ipc_client_stereo_camera_stream_get_transport(conn(c), stream_id, out_layout, out_section, out_wake);
}

static xrt_result_t
c_acquire(struct xrt_stereo_camera_client *c,
          uint64_t stream_id,
          bool *out_ready,
          struct xrt_stereo_camera_frame_info *out_frame,
          struct xrt_app_share_frame_info *out_app,
          struct xrt_stereo_camera_capture_result *out_result)
{
	return ipc_client_stereo_camera_acquire_ex(conn(c), stream_id, out_ready, out_frame, out_app, out_result);
}

static xrt_result_t
c_get_app_source(struct xrt_stereo_camera_client *c, uint64_t camera_id, struct xrt_app_share_source_info *out)
{
	return ipc_client_stereo_camera_get_app_source(conn(c), camera_id, out);
}

static xrt_result_t
c_stats(struct xrt_stereo_camera_client *c, uint64_t stream_id, struct xrt_stereo_camera_stream_stats *out)
{
	return ipc_client_stereo_camera_stats(conn(c), stream_id, out);
}

static xrt_result_t
c_poll_event(struct xrt_stereo_camera_client *c, bool *out_has, struct xrt_stereo_camera_event *out_event)
{
	return ipc_client_stereo_camera_poll_event(conn(c), out_has, out_event);
}

static xrt_result_t
c_control(struct xrt_stereo_camera_client *c, uint32_t op, uint32_t arg, uint32_t *out_value)
{
	return ipc_client_stereo_camera_control(conn(c), op, arg, out_value);
}

static xrt_result_t
c_get_modes(struct xrt_stereo_camera_client *c, uint64_t camera_id, struct xrt_stereo_camera_mode_list *out)
{
	return ipc_client_stereo_camera_get_modes(conn(c), camera_id, out);
}

static xrt_result_t
c_get_control_caps(struct xrt_stereo_camera_client *c, uint64_t camera_id, struct xrt_stereo_camera_control_caps *out)
{
	return ipc_client_stereo_camera_get_control_caps(conn(c), camera_id, out);
}

static xrt_result_t
c_set_controls(struct xrt_stereo_camera_client *c, uint64_t stream_id, const struct xrt_stereo_camera_controls *ctl)
{
	return ipc_client_stereo_camera_set_controls(conn(c), stream_id, ctl);
}

static xrt_result_t
c_release_controls(struct xrt_stereo_camera_client *c, uint64_t stream_id)
{
	return ipc_client_stereo_camera_release_controls(conn(c), stream_id);
}

static xrt_result_t
c_request_still(struct xrt_stereo_camera_client *c,
                uint64_t stream_id,
                const struct xrt_stereo_camera_still_request *req,
                uint64_t *out_request_id)
{
	return ipc_client_stereo_camera_request_still(conn(c), stream_id, req, out_request_id);
}

static xrt_result_t
c_acquire_still(struct xrt_stereo_camera_client *c,
                uint64_t stream_id,
                uint64_t request_id,
                struct xrt_stereo_camera_still_info *out_info,
                xrt_shmem_handle_t *out_section)
{
	return ipc_client_stereo_camera_acquire_still(conn(c), stream_id, request_id, out_info, out_section);
}

static xrt_result_t
c_release_still(struct xrt_stereo_camera_client *c, uint64_t stream_id, uint64_t request_id)
{
	return ipc_client_stereo_camera_release_still(conn(c), stream_id, request_id);
}

static xrt_result_t
c_get_refinement(struct xrt_stereo_camera_client *c, uint64_t camera_id, struct xrt_stereo_camera_refinement *out)
{
	return ipc_client_stereo_camera_get_refinement(conn(c), camera_id, out);
}

static void
cache_drop_entry(struct scam_cache_entry *e)
{
	if (e->used) {
		u_graphics_buffer_unref(&e->buffer);
	}
	memset(e, 0, sizeof(*e));
}

static bool
set_in_use(struct ipc_stereo_camera_client *ic, uint64_t stream_id, uint64_t set)
{
	for (uint32_t i = 0; i < SCAM_HELD_MAX; i++) {
		if (ic->held[i].used && ic->held[i].stream_id == stream_id && ic->held[i].set == set) {
			return true;
		}
	}
	return false;
}

//! Drop @p stream_id's entries of sets other than @p keep_set that no held frame uses.
static void
cache_trim_locked(struct ipc_stereo_camera_client *ic, uint64_t stream_id, uint64_t keep_set)
{
	for (uint32_t i = 0; i < SCAM_CACHE_MAX; i++) {
		struct scam_cache_entry *e = &ic->cache[i];
		if (e->used && e->stream_id == stream_id && e->set != keep_set && !set_in_use(ic, stream_id, e->set)) {
			cache_drop_entry(e);
		}
	}
}

//! Takes ownership of @p buffer (replacing any entry of the same key).
static bool
cache_put_locked(struct ipc_stereo_camera_client *ic,
                 uint64_t stream_id,
                 uint64_t set,
                 uint32_t index,
                 xrt_graphics_buffer_handle_t buffer)
{
	struct scam_cache_entry *free_e = NULL;
	for (uint32_t i = 0; i < SCAM_CACHE_MAX; i++) {
		struct scam_cache_entry *e = &ic->cache[i];
		if (e->used && e->stream_id == stream_id && e->set == set && e->index == index) {
			u_graphics_buffer_unref(&e->buffer);
			e->buffer = buffer;
			return true;
		}
		if (!e->used && free_e == NULL) {
			free_e = e;
		}
	}
	if (free_e == NULL) {
		u_graphics_buffer_unref(&buffer);
		return false;
	}
	free_e->used = true;
	free_e->stream_id = stream_id;
	free_e->set = set;
	free_e->index = index;
	free_e->buffer = buffer;
	return true;
}

static struct scam_cache_entry *
cache_get_locked(struct ipc_stereo_camera_client *ic, uint64_t stream_id, uint64_t set, uint32_t index)
{
	for (uint32_t i = 0; i < SCAM_CACHE_MAX; i++) {
		struct scam_cache_entry *e = &ic->cache[i];
		if (e->used && e->stream_id == stream_id && e->set == set && e->index == index) {
			return e;
		}
	}
	return NULL;
}

static void
held_remove_locked(struct ipc_stereo_camera_client *ic, uint64_t stream_id, uint64_t frame_index)
{
	for (uint32_t i = 0; i < SCAM_HELD_MAX; i++) {
		if (ic->held[i].used && ic->held[i].stream_id == stream_id && ic->held[i].frame_index == frame_index) {
			memset(&ic->held[i], 0, sizeof(ic->held[i]));
		}
	}
}

//! Forget everything of @p stream_id (its destroy); 0 = every stream (instance destroy).
static void
cache_drop_stream(struct ipc_stereo_camera_client *ic, uint64_t stream_id)
{
	os_mutex_lock(&ic->lock);
	for (uint32_t i = 0; i < SCAM_CACHE_MAX; i++) {
		if (ic->cache[i].used && (stream_id == 0 || ic->cache[i].stream_id == stream_id)) {
			cache_drop_entry(&ic->cache[i]);
		}
	}
	for (uint32_t i = 0; i < SCAM_HELD_MAX; i++) {
		if (ic->held[i].used && (stream_id == 0 || ic->held[i].stream_id == stream_id)) {
			memset(&ic->held[i], 0, sizeof(ic->held[i]));
		}
	}
	os_mutex_unlock(&ic->lock);
}

static void
close_sync(xrt_graphics_sync_handle_t *h)
{
	u_graphics_sync_unref(h);
}

static xrt_result_t
c_acquire_gpu(struct xrt_stereo_camera_client *c,
              uint64_t stream_id,
              bool *out_ready,
              struct xrt_stereo_camera_frame_info *out_frame,
              struct xrt_stereo_camera_gpu_frame_info *out_gpu,
              struct xrt_stereo_camera_capture_result *out_result,
              void *out_buffers[2],
              int32_t out_acquire_fences[2])
{
	struct ipc_stereo_camera_client *ic = (struct ipc_stereo_camera_client *)c;
	*out_ready = false;
	U_ZERO(out_frame);
	U_ZERO(out_gpu);
	U_ZERO(out_result);
	out_buffers[0] = out_buffers[1] = NULL;
	out_acquire_fences[0] = out_acquire_fences[1] = -1;
	if (ic->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	os_mutex_lock(&ic->lock);
	xrt_graphics_buffer_handle_t bufs[2] = {XRT_GRAPHICS_BUFFER_HANDLE_INVALID, XRT_GRAPHICS_BUFFER_HANDLE_INVALID};
	xrt_result_t xret = ipc_call_stereo_camera_acquire_gpu(ic->ipc_c, stream_id, out_ready, out_frame, out_gpu,
	                                                       out_result, bufs, 2);
	if (xret != XRT_SUCCESS || out_gpu->granted == 0 || !*out_ready) {
		for (int i = 0; i < 2; i++) {
			u_graphics_buffer_unref(&bufs[i]);
		}
		os_mutex_unlock(&ic->lock);
		if (xret != XRT_SUCCESS) {
			*out_ready = false;
		}
		return xret;
	}
	// The buffers this stream had not received for this set, in eye order.
	uint32_t n = 0;
	for (int e = 0; e < 2; e++) {
		if ((out_gpu->sent_mask & (1u << e)) != 0 && n < 2) {
			(void)cache_put_locked(ic, stream_id, out_gpu->buffer_set_id, out_gpu->buffer_index[e],
			                       bufs[n]);
			bufs[n++] = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
		}
	}
	for (int i = 0; i < 2; i++) {
		u_graphics_buffer_unref(&bufs[i]); // more than announced: never
	}
	bool have = true;
	for (int e = 0; e < 2; e++) {
		struct scam_cache_entry *ce =
		    cache_get_locked(ic, stream_id, out_gpu->buffer_set_id, out_gpu->buffer_index[e]);
		have = have && ce != NULL;
#if defined(XRT_GRAPHICS_BUFFER_HANDLE_IS_AHARDWAREBUFFER)
		out_buffers[e] = ce != NULL ? (void *)ce->buffer : NULL;
#else
		have = false; // no hardware buffers on this platform (the service never grants)
#endif
	}
	if (!have) {
		// The service sent a buffer we could not keep: give the frame back and say so.
		os_mutex_unlock(&ic->lock);
		xrt_graphics_sync_handle_t none = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
		(void)ipc_call_stereo_camera_release_gpu(ic->ipc_c, stream_id, out_frame->frame_index, &none, 0);
		*out_ready = false;
		out_buffers[0] = out_buffers[1] = NULL;
		return XRT_ERROR_ALLOCATION;
	}
	struct scam_held *h = &ic->held[ic->held_next];
	ic->held_next = (ic->held_next + 1u) % SCAM_HELD_MAX;
	h->used = true;
	h->stream_id = stream_id;
	h->frame_index = out_frame->frame_index;
	h->set = out_gpu->buffer_set_id;
	cache_trim_locked(ic, stream_id, out_gpu->buffer_set_id);
	os_mutex_unlock(&ic->lock);

	if (out_gpu->fence_mask != 0) {
		xrt_graphics_sync_handle_t fences[2] = {XRT_GRAPHICS_SYNC_HANDLE_INVALID,
		                                        XRT_GRAPHICS_SYNC_HANDLE_INVALID};
		uint32_t mask = 0;
		xrt_result_t fx = ipc_call_stereo_camera_acquire_gpu_fences(ic->ipc_c, stream_id,
		                                                            out_frame->frame_index, &mask, fences, 2);
		uint32_t k = 0;
		for (int e = 0; e < 2 && fx == XRT_SUCCESS; e++) {
			if ((mask & (1u << e)) != 0 && k < 2) {
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
				out_acquire_fences[e] = fences[k];
				fences[k] = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
#endif
				k++;
			}
		}
		for (int i = 0; i < 2; i++) {
			close_sync(&fences[i]);
		}
		if (fx != XRT_SUCCESS) {
			return fx; // the frame stays held: the app releases it like any other
		}
	}
	return XRT_SUCCESS;
}

static xrt_result_t
c_release_gpu(struct xrt_stereo_camera_client *c, uint64_t stream_id, uint64_t frame_index, int32_t release_fence)
{
	struct ipc_stereo_camera_client *ic = (struct ipc_stereo_camera_client *)c;
	if (ic->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	xrt_graphics_sync_handle_t fence = XRT_GRAPHICS_SYNC_HANDLE_INVALID;
	uint32_t count = 0;
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
	if (release_fence >= 0) {
		fence = release_fence;
		count = 1;
	}
#else
	if (release_fence >= 0) {
		return XRT_ERROR_INPUT_UNSUPPORTED; // no sync_file on this platform
	}
#endif
	// The socket carries a copy; ours is closed only once the service took it.
	xrt_result_t xret = ipc_call_stereo_camera_release_gpu(ic->ipc_c, stream_id, frame_index, &fence, count);
	if (xret == XRT_SUCCESS) {
#if defined(XRT_GRAPHICS_SYNC_HANDLE_IS_FD)
		if (release_fence >= 0) {
			close(release_fence);
		}
#endif
		os_mutex_lock(&ic->lock);
		held_remove_locked(ic, stream_id, frame_index);
		os_mutex_unlock(&ic->lock);
	}
	return xret;
}

static xrt_result_t
c_stream_get_d3d11(struct xrt_stereo_camera_client *c,
                   uint64_t stream_id,
                   struct xrt_stereo_camera_d3d11_info *out_info,
                   xrt_graphics_buffer_handle_t out_handles[5])
{
	struct ipc_stereo_camera_client *ic = (struct ipc_stereo_camera_client *)c;
	for (uint32_t i = 0; i < 5; i++) {
		out_handles[i] = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	}
	if (ic->ipc_c == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	return ipc_call_stereo_camera_stream_get_d3d11(ic->ipc_c, stream_id, out_info, out_handles, 5);
}

void
ipc_client_stereo_camera_client_destroy(struct xrt_stereo_camera_client **cp)
{
	if (cp == NULL || *cp == NULL) {
		return;
	}
	struct ipc_stereo_camera_client *ic = (struct ipc_stereo_camera_client *)*cp;
	cache_drop_stream(ic, 0);
	os_mutex_destroy(&ic->lock);
	free(ic);
	*cp = NULL;
}

struct xrt_stereo_camera_client *
ipc_client_stereo_camera_client_create(struct ipc_connection *ipc_c)
{
	struct ipc_stereo_camera_client *c = U_TYPED_CALLOC(struct ipc_stereo_camera_client);
	c->ipc_c = ipc_c;
	os_mutex_init(&c->lock);
	for (uint32_t i = 0; i < SCAM_CACHE_MAX; i++) {
		c->cache[i].buffer = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	}
	c->base.count = c_count;
	c->base.get_properties = c_get_properties;
	c->base.get_calibration = c_get_calibration;
	c->base.get_refinement = c_get_refinement;
	c->base.stream_create = c_stream_create;
	c->base.stream_destroy = c_stream_destroy;
	c->base.stream_start = c_stream_start;
	c->base.stream_stop = c_stream_stop;
	c->base.stream_get_transport = c_stream_get_transport;
	c->base.acquire = c_acquire;
	c->base.get_app_source = c_get_app_source;
	c->base.stats = c_stats;
	c->base.poll_event = c_poll_event;
	c->base.control = c_control;
	c->base.get_modes = c_get_modes;
	c->base.get_control_caps = c_get_control_caps;
	c->base.set_controls = c_set_controls;
	c->base.release_controls = c_release_controls;
	c->base.request_still = c_request_still;
	c->base.acquire_still = c_acquire_still;
	c->base.release_still = c_release_still;
	c->base.acquire_gpu = c_acquire_gpu;
	c->base.release_gpu = c_release_gpu;
	c->base.stream_get_d3d11 = c_stream_get_d3d11;
	return &c->base;
}
