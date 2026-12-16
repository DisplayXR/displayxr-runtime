// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  A scriptable CPU conversion provider for the conversion-core tests
 *         (tests_conv_lanes). Implements xrt_conversion_plugin_iface on the
 *         CPU memory kind only; every [S] call is instrumented (concurrency,
 *         flags seen, timings) so the tests can check the threading contract.
 *
 * Not the shipping DisplayXR-SimConversion provider (src/xrt/drivers/
 * sim_conversion, #2002): this one exists to exercise the core's lanes.
 */

#pragma once

#include "xrt/xrt_conversion_plugin.h"

#include "os/os_threading.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CONV_FAKE_MAX_CAPS 8u

struct conv_fake_cap
{
	struct xrt_conv_capability cap;
	uint32_t state; //!< XRT_CONV_STATE_* reported by get_state
	uint32_t failure_reason;
	uint32_t retryable;
	float progress;
	uint32_t warm_ms;    //!< warm() duration
	uint32_t convert_ms; //!< stream_convert() duration
	uint32_t job_ms;     //!< job_execute() duration
	uint64_t job_bytes;  //!< bytes written to the primary sink
	uint32_t job_blob_format; //!< XRT_CONV_BLOB_* of the job blob; 0 = SPZ
	uint32_t job_refusal;     //!< ADR-057: != 0 = the job is refused with this XRT_CONV_REFUSAL_* (fails, no blob)
	uint32_t job_flags_seen;  //!< ADR-057: xrt_conv_job_in::job_flags of the last job
	//! XR_DXR_lift spec 6: the blob bytes to write (job_bytes of them) instead
	//! of the generated pattern; NULL = the pattern.
	const uint8_t *job_blob;
	//! Spec 6: splat facts to report (intrinsics etc.; blob_format / splat_count
	//! are filled by the fake); used when job_report_facts.
	bool job_report_facts;
	struct xrt_conv_splat_info job_splat_info;
	uint32_t job_in_width_seen, job_in_height_seen; //!< first input image of the last job
	float job_focal_seen;                           //!< xrt_conv_params::focal_px of the last job
	float convergence_value;  //!< > 0: reported (decoded units) on every depth result
	float relief_scale;       //!< != 0: relief reported on every depth result
	float relief_offset;
	float near_value, far_value; //!< reported (depth readings) on every depth result when > 0
	bool fail_converts;  //!< converts fail and the cap turns FAILED(DEVICE_LOST)
	//! State a successful warm ends in (0 = READY); e.g. ABSENT for a provider
	//! that declares itself unavailable after trying (#2029). retryable 0.
	uint32_t warm_end_state;
	uint32_t warm_end_reason;    //!< with warm_end_state: XRT_CONV_FAIL_* reported (0 = unchanged)
	uint32_t warm_end_retryable; //!< with warm_end_state: retryable reported (default 0)
	//! A warm of a FAILED capability keeps reporting FAILED while it runs (a
	//! satellite's cached answer moves only when the host reports) and ends
	//! READY: the cause of the failure went away.
	bool warm_recovers;
};

struct conv_fake_provider
{
	struct xrt_conversion_plugin_iface iface;
	char id[64];
	struct os_mutex mtx;
	uint32_t cap_count;
	struct conv_fake_cap caps[CONV_FAKE_MAX_CAPS];
	uint64_t generation;
	uint32_t cancel_poll_ms; //!< job / warm cancel polling period (default 10)
	uint32_t stream_destroy_ms; //!< stream_destroy() duration (holds a rebind open)
	uint32_t refuse_creates;    //!< refuse this many stream_create calls (UINT32_MAX = all), then accept
	uint32_t create_outputs_ok; //!< != 0: refuse a stream_create asking for any other output

	/* Instrumentation (read under mtx). */
	uint32_t in_flight;
	uint32_t max_in_flight;
	uint64_t warms, converts, jobs, streams_created, streams_destroyed;
	uint64_t creates_refused;
	uint64_t resets_seen;       //!< converts carrying XRT_CONV_FRAME_RESET
	uint64_t first_frame_flags; //!< frame_flags of the first convert of the last created stream
	bool first_frame_pending;
	struct xrt_conv_params last_params;
	struct xrt_conv_image last_input; //!< images[0] of the last convert (the slot image the runtime filled)
	uint64_t job_cancel_seen_ns; //!< when job_execute observed is_cancelled
	uint64_t job_started_ns;
	bool job_running;
	bool destroyed;
};

/*! Initialise a provider with no capabilities (add them with conv_fake_add_cap). */
void
conv_fake_init(struct conv_fake_provider *f, const char *id);

void
conv_fake_fini(struct conv_fake_provider *f);

/*! Add a capability: task, lanes, outputs, flags; sensible defaults for the
 *  rest (CPU import, RGBA8 input, R32F depth, METRIC depth, views 2..8,
 *  PERMISSIVE). Starts INSTALLED. Returns the cap entry for tweaking. */
struct conv_fake_cap *
conv_fake_add_cap(
    struct conv_fake_provider *f, uint32_t cap_id, uint32_t task, uint32_t lanes, uint32_t outputs, uint32_t flags);

/*!
 * Provider status every fake reports (get_provider_status takes no instance):
 * 0 = UNKNOWN (default), 2 = PLATFORM_ABSENT, 5 = INCOMPATIBLE. Tests that set
 * it reset it to 0.
 */
extern uint32_t conv_fake_platform_state;

//! Script a state (bumps the generation when @p bump).
void
conv_fake_set_state(struct conv_fake_provider *f, uint32_t cap_id, uint32_t state, uint32_t reason, bool bump);

struct conv_fake_cap *
conv_fake_find(struct conv_fake_provider *f, uint32_t cap_id);

static inline struct xrt_conversion_plugin_instance *
conv_fake_inst(struct conv_fake_provider *f)
{
	return (struct xrt_conversion_plugin_instance *)(void *)f;
}

#ifdef __cplusplus
}
#endif
