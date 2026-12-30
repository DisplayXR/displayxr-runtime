// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The satellite host proxy: a conv_host (conv_host_iface.h) whose
 *         provider runs in a supervised `displayxr-conversion-host` process
 *         (ADR-053 D5; roadmap conversion-providers.md §3.4, §3.5).
 *
 * The service never loads the provider binary. The proxy spawns the host
 * lazily (conv_supervisor.h decides when), speaks the control channel and the
 * shm rings of conv_host_wire.h, answers the [C] calls from what the host
 * described, and turns the host's lifetime into the core's lifecycle events
 * (CONV_HOST_EV_LOST / RESTORED / CRASH_LOOP / FAILED).
 *
 * Memory lanes:
 *  - CPU (portable, every OS): the lane's shm section holds the two rings and,
 *    after them, a SCRATCH area. A CPU input image is registered once per slot
 *    lifetime at a scratch offset (conv_host_wire_register_image.image.
 *    shm_offset) and its bytes are copied there before each submit. A CPU
 *    output is host-allocated: OUTPUT_IMAGE carries a host-created shm section
 *    as handle [0] (bytes at image.shm_offset in it), which the service maps
 *    and copies into the runtime's ring target after the completion record.
 *  - GPU (Windows, D3D11 NT handle + shared fence): conv_host_proxy_gpu_ops,
 *    supplied by the service. FENCE RULE: the service never enqueues a GPU wait
 *    on a host-signalled fence on any compositor context; the proxy observes
 *    the completion record's fence value from the CPU (gpu->observe_fence, with
 *    a timeout) before the copy into the ring target is issued.
 *
 * Threads per proxy: the supervisor thread (spawn, process wait, bring-up,
 * loss), the channel reader (per host incarnation), and one command worker
 * (one [S] call in flight; the host enforces the provider's own threading).
 *
 * Not built on Android (its `:conversion` service is a different mechanism).
 *
 * @ingroup aux_conversion
 */

#pragma once

#include "conv_host_iface.h"
#include "conv_supervisor.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*!
 * The GPU half of a satellite lane, implemented by the graphics backend that
 * owns the service's device (Windows D3D11: d3d11_conv_host_lane.cpp). Every
 * call is made on the proxy's command worker, with no proxy lock held.
 */
struct conv_host_proxy_gpu_ops
{
	void *ud;

	/*! Open a host output (a pulled NT handle, now owned by the callee) on
	 *  the service's device. *out_ctx is passed back to copy / close. */
	bool (*open_output)(void *ud, uint64_t handle, const struct xrt_conv_image *desc, void **out_ctx);

	//! Open a host-created output fence (a pulled NT handle, now owned by the callee).
	bool (*open_fence)(void *ud, uint64_t handle, void **out_fence);

	/*! THE FENCE RULE: block the calling (worker) thread until @p fence
	 *  reaches @p value or @p timeout_ms passes. CPU only: never a GPU wait.
	 *  false = timed out / device lost. */
	bool (*observe_fence)(void *ud, void *fence, uint64_t value, uint32_t timeout_ms);

	//! Copy an opened host output into the runtime's target (already observed complete).
	bool (*copy_output)(void *ud, void *src_ctx, const struct xrt_conv_image *dst);

	void (*close_output)(void *ud, void *ctx);
	void (*close_fence)(void *ud, void *fence);

	//! Free @p ud (the proxy owns the ops once created; NULL = nothing to free).
	void (*destroy)(void *ud);

	/*! macOS lane (conv_host_wire_image_by_id kinds): the ID the wire image
	 *  carries for a service input @p img, whose handle cannot ride the frame
	 *  (a global IOSurface's IOSurfaceID). 0 = cannot send it. NULL on lanes
	 *  whose handles are descriptors. For such kinds open_output's @p handle
	 *  is that ID too (nothing to close). */
	uint64_t (*input_wire_id)(void *ud, const struct xrt_conv_image *img);
};

enum conv_host_trust_mode
{
	CONV_HOST_TRUST_INHERIT = 0, //!< not passed: the host applies the platform policy
	CONV_HOST_TRUST_AUDIT = 1,   //!< --trust-enforce 0
	CONV_HOST_TRUST_ENFORCE = 2, //!< --trust-enforce 1
};

struct conv_host_proxy_config
{
	const char *provider_id;     //!< registry id (CONV_HOST_ARG_PROVIDER)
	const char *provider_binary; //!< absolute path of the provider DLL / .so (CONV_HOST_ARG_BINARY)
	const char *host_exe;        //!< absolute path of displayxr-conversion-host(.exe)
	uint64_t adapter_luid;       //!< the service's ingest adapter; 0 = CPU / any

	//! Supervisor timings; NULL = the §3.4 defaults (tests shorten them).
	const struct conv_supervisor_config *supervisor;

	/*! How long a starting host may take to connect its channel and say
	 *  hello. A start costs ~4 s at best, far more under load: default and
	 *  floor CONV_HOST_PROXY_CONNECT_TIMEOUT_MS_DEFAULT (0 = the default). The
	 *  supervisor's hello timeout is raised to it. */
	uint32_t connect_timeout_ms;

	//! CPU scratch bytes per lane (input images); 0 = default (64 MiB).
	uint64_t scratch_bytes;

	//! The GPU lane; NULL = CPU memory only.
	const struct conv_host_proxy_gpu_ops *gpu;

	/*! The host's provenance-gate mode (ADR-054 N4b): CONV_HOST_TRUST_INHERIT (0,
	 *  the default: nothing is passed, the host applies the platform policy) or
	 *  CONV_HOST_TRUST_AUDIT / _ENFORCE, passed as CONV_HOST_ARG_TRUST_ENFORCE. A
	 *  parent sets AUDIT only when it holds that override in-process itself
	 *  (test harnesses with unsigned build-tree providers under elevation). */
	uint32_t trust_enforce;

	//! Extra host arguments (tests: a scripted host); appended after the standard ones.
	const char *const *extra_args;
	uint32_t extra_arg_count;

	/*! Append the host's stdout / stderr here (UTF-8 path; NULL = discard).
	 *  This catches what never reaches the host's own log: a provider's
	 *  fprintf(stderr) (a backend fallback, a library's warning) and anything
	 *  printed before the host's logger starts or as it crashes. Before each
	 *  spawn the file moves to `<path>.1` once past
	 *  CONV_HOST_PROXY_LOG_MAX_BYTES, and one start line is appended. A file
	 *  that cannot be written never stops the host: its output is discarded. */
	const char *log_path;

	/*! Spawn the host as soon as the proxy exists, to describe it. Default
	 *  false: the describe cache answers and the first warm / create spawns
	 *  the host (roadmap §3.4 "Spawn"); with no cached describe at all, the
	 *  service calls conv_host_proxy_request_describe instead. */
	bool spawn_for_describe;

	/*! The maintenance-mutex probe (roadmap §3.6): true while an installer
	 *  holds `Global\DisplayXR-ConvMaintenance-<id>`. NULL = the OS check
	 *  (os_named_mutex_held on Windows; never held on POSIX). Tests on every
	 *  OS substitute their own. Called on the supervisor thread, no lock held. */
	bool (*maintenance_held)(void *ud, const char *provider_id);
	void *maintenance_ud;

	/*! #2793 (discovery spec §3.8.1): is the provider's registration still the
	 *  one this proxy is bound to? Asked before EVERY host spawn (one registry
	 *  read per start), so the spawn and the owner's rescan decide on the same
	 *  row: an installer or an uninstaller changes the row while it holds the
	 *  maintenance mutex, and the supervisor sees the release before the
	 *  owner's rescan has run. false = the row changed or is gone: the spawn
	 *  is taken back (no host on the binary that is leaving, no crash
	 *  accounting) and nothing spawns until the owner has re-read the row --
	 *  conv_host_proxy_rebind, or
	 *  conv_host_proxy_set_registration_pending(h, false). @p provider_binary
	 *  is the path the spawn would pass. NULL = always current. Called on the
	 *  supervisor thread, no lock held; it must not call back into the
	 *  proxy. */
	bool (*registration_current)(void *ud, const char *provider_id, const char *provider_binary);
	void *registration_ud;
};

//! conv_host_proxy_config::log_path moves to `<path>.1` at a spawn past this size.
#define CONV_HOST_PROXY_LOG_MAX_BYTES (1024u * 1024u)

//! Default (and floor) of conv_host_proxy_config::connect_timeout_ms.
#define CONV_HOST_PROXY_CONNECT_TIMEOUT_MS_DEFAULT 20000u

//! Defaults: connect_timeout_ms = 20 s; everything else 0 / NULL / false.
void
conv_host_proxy_config_defaults(struct conv_host_proxy_config *cfg);

/*!
 * Create the proxy. Nothing is spawned here unless spawn_for_describe;
 * conv_core_add_provider (desc.host) takes ownership.
 */
xrt_result_t
conv_host_proxy_create(const struct conv_host_proxy_config *cfg, struct conv_host **out_host);

/*! The provider has no cached describe (first ever run): spawn the host once
 *  to describe it; the idle exit reclaims it afterwards. */
void
conv_host_proxy_request_describe(struct conv_host *h);

/*!
 * The service's ingest adapter is known (the GPU side attached): later spawns
 * pass it as --adapter-luid, and a live host on another adapter is restarted
 * on it (closed-for-update shape: no crash accounting; the core re-warms on
 * RESTORED). @p gpu (may be NULL), the D3D11 lane on that adapter, is adopted
 * when the proxy has none yet, else destroyed.
 */
void
conv_host_proxy_set_adapter(struct conv_host *h, uint64_t adapter_luid, const struct conv_host_proxy_gpu_ops *gpu);

/*!
 * The provider's registry row or manifest changed (a re-registration, a new
 * `Version`, another `Binary`): clears the supervisor's FAILED and UPDATING
 * gates (roadmap §3.6 respawn rule (i)). A respawn still waits for demand and
 * a free maintenance mutex.
 */
void
conv_host_proxy_config_changed(struct conv_host *h);

/*!
 * The model store gained a model this provider can use (discovery spec §5.6.3):
 * a provider may choose its backend and model once, when its host starts, so
 * restart the host as soon as nothing uses it -- at once when it is idle, else
 * when the last stream, call or model download ends. Closed for update: no
 * backoff, no crash accounting, the respawn is owed, and the core re-warms what
 * was warm. With no host process there is nothing to do: the next start looks
 * at the store itself. Only this provider's host is touched.
 */
void
conv_host_proxy_restart_when_idle(struct conv_host *h);

/*!
 * The provider's registration now names another binary (discovery spec
 * §3.8.1): every later spawn passes @p provider_binary as the host's binary
 * argument, the describe the proxy holds (the previous binary's) is dropped
 * so the new one is described at its first spawn, and that spawn is requested
 * (it still waits for a free maintenance mutex). A host still alive on the
 * previous binary is closed the closed-for-update way (exit 20 shape: no
 * backoff, no crash accounting; the core's tasks read WARMING(updating) and
 * re-warm on RESTORED), so it is never reused for the new binary. @p replaced says the
 * file at an unchanged path is another binary (its size or mtime moved: a
 * package manager renamed a new file over it, which leaves a running host on
 * the old one). A no-op (false) when the path is the one already bound and
 * @p replaced is false. Follow with conv_host_proxy_config_changed.
 */
bool
conv_host_proxy_rebind(struct conv_host *h, const char *provider_binary, bool replaced);

/*!
 * #2793: hold (true) or release (false) host spawns on the provider's
 * registration, independently of the maintenance mutex. The owner sets it
 * when the row is gone (an uninstalled provider's host is never started) and
 * clears it once it has re-read a row that is present; the proxy sets it
 * itself when conv_host_proxy_config::registration_current answers false.
 * conv_host_proxy_rebind clears it too. A host already running is not
 * touched.
 */
void
conv_host_proxy_set_registration_pending(struct conv_host *h, bool pending);

//! Is a spawn held on the registration (conv_host_proxy_set_registration_pending)? Diagnostics, tests.
bool
conv_host_proxy_registration_pending(struct conv_host *h);

//! The binary path the next spawn passes (diagnostics, tests).
void
conv_host_proxy_get_binary(struct conv_host *h, char *buf, size_t size);

//! The maintenance-mutex name for @p provider_id: `Global\DisplayXR-ConvMaintenance-<id>`.
void
conv_host_proxy_maintenance_mutex_name(const char *provider_id, char *buf, size_t size);

//! The LUID the current / last host was spawned with, and the one it said it opened.
void
conv_host_proxy_get_adapter(struct conv_host *h, uint64_t *out_spawned, uint64_t *out_hello);

//! Diagnostics: the supervisor's view (state, restarts, last exit) and the host pid (0 = none).
void
conv_host_proxy_get_status(struct conv_host *h, struct conv_supervisor_status *out_status, long *out_pid);

#ifdef __cplusplus
}
#endif
