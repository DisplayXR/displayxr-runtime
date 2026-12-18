// Copyright 2026, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  The satellite host proxy (see conv_host_proxy.h).
 *
 * Locks: p->m guards everything below except the rings / scratch / host
 * output mappings (worker only) and the channel's send side (p->send_mtx,
 * leaf). Neither is held across a wait for the host, and on_complete /
 * on_event are called with no proxy lock held.
 *
 * Epoch: bumped under p->m the moment a host loss is seen and BEFORE any
 * pending request, queued or in-flight command is failed (conv_host_iface.h).
 *
 * @ingroup aux_conversion
 */

#include "conv_host_proxy.h"
#include "conv_host_wire.h"

#include "os/os_process.h"
#include "os/os_threading.h"
#include "os/os_time.h"
#include "util/u_git_tag.h"
#include "util/u_logging.h"
#include "util/u_shm_ring.h"

#include "xrt/xrt_config_os.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef XRT_OS_WINDOWS
#include "xrt/xrt_windows.h"
#else
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif


/*
 *
 * Limits and timings.
 *
 */

#define PX_MAX_IMAGES 256u   //!< registered image slots per incarnation
#define PX_MAX_PENDING 32u   //!< control requests in flight
#define PX_MAX_STREAMS 64u   //!< provider streams per incarnation
#define PX_MAX_OUTPUTS 128u  //!< host outputs per incarnation (sets x roles)
#define PX_MAX_SYNCS 32u     //!< host output fences per incarnation
#define PX_IDX_BITS 16u      //!< image index = epoch << 16 | slot
#define PX_SCRATCH_DEFAULT (64ull * 1024ull * 1024ull)
#define PX_ALIGN 4096ull

#define PX_REQUEST_TIMEOUT_MS 5000u    //!< ordinary control requests
#define PX_ACTIVATE_TIMEOUT_MS 30000u  //!< ACTIVATE: the provider may ask its licence server (ADR-054 N5)
#define PX_SLICE_MS 50u                //!< worker / supervisor wait slice
#define PX_FENCE_TIMEOUT_MS 2000u      //!< CPU fence observe per result
#define PX_SPAWN_EXIT_GRACE_MS 1000u   //!< a host that never connected: did it die on its own?
//! A closed channel: wait this long for the host's own exit and its REAL code
//! before killing it (a loaded box exits slowly; a kill's 30 would also turn an
//! exit 20 "closed for update" into a crash, #2056).
#define PX_CHANNEL_EXIT_GRACE_MS 5000u
#define PX_MAINTENANCE_POLL_NS (1000ull * 1000000ull)

static uint64_t
now_ns(void)
{
	return os_monotonic_get_ns();
}


/*
 *
 * Shared memory (the lane: rings + scratch; host CPU outputs).
 *
 */

struct px_shm
{
	uint64_t handle; //!< native (HANDLE / fd); OS_NATIVE_HANDLE_INVALID = none
	uint8_t *ptr;
	uint64_t bytes;
};

static void
px_shm_close(struct px_shm *s)
{
#ifdef XRT_OS_WINDOWS
	if (s->ptr != NULL) {
		UnmapViewOfFile(s->ptr);
	}
#else
	if (s->ptr != NULL) {
		munmap(s->ptr, (size_t)s->bytes);
	}
#endif
	if (s->handle != OS_NATIVE_HANDLE_INVALID && s->handle != 0) {
		os_native_handle_close(s->handle);
	}
	s->handle = OS_NATIVE_HANDLE_INVALID;
	s->ptr = NULL;
	s->bytes = 0;
}

static bool
px_shm_create(struct px_shm *s, uint64_t bytes)
{
	s->handle = OS_NATIVE_HANDLE_INVALID;
	s->ptr = NULL;
	s->bytes = bytes;
#ifdef XRT_OS_WINDOWS
	HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, (DWORD)(bytes >> 32),
	                              (DWORD)(bytes & 0xFFFFFFFFu), NULL);
	if (h == NULL) {
		return false;
	}
	void *p = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)bytes);
	if (p == NULL) {
		CloseHandle(h);
		return false;
	}
	s->handle = (uint64_t)(uintptr_t)h;
	s->ptr = (uint8_t *)p;
#else
	/* macOS caps a POSIX shm name at PSHMNAMLEN = 31 characters and fails
	 * longer ones with ENAMETOOLONG, so the decimal pid + nanoseconds name
	 * this used ("/dxr-conv-<pid>-<ns>", ~35) never opened there and no
	 * out-of-process conversion lane could start. Hex pid + the low 32 bits
	 * of the clock is at most 23 characters; the name is unlinked at once,
	 * so it only has to be unique for the open, and O_EXCL + a retry on
	 * EEXIST covers a collision. */
	int fd = -1;
	for (int attempt = 0; attempt < 8 && fd < 0; attempt++) {
		char name[32];
		(void)snprintf(name, sizeof(name), "/dxrc-%lx-%x", (unsigned long)os_process_current_pid(),
		               (unsigned)(now_ns() + (uint64_t)attempt));
		fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
		if (fd >= 0) {
			(void)shm_unlink(name);
		} else if (errno != EEXIST) {
			return false;
		}
	}
	if (fd < 0) {
		return false;
	}
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	if (ftruncate(fd, (off_t)bytes) != 0) {
		close(fd);
		return false;
	}
	void *p = mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (p == MAP_FAILED) {
		close(fd);
		return false;
	}
	s->handle = (uint64_t)fd;
	s->ptr = (uint8_t *)p;
#endif
	return true;
}

//! Map a received section (takes ownership of @p handle). @p bytes 0 = the whole section.
static bool
px_shm_map(struct px_shm *s, uint64_t handle, uint64_t bytes)
{
	s->handle = handle;
	s->ptr = NULL;
	s->bytes = bytes;
#ifdef XRT_OS_WINDOWS
	void *p = MapViewOfFile((HANDLE)(uintptr_t)handle, FILE_MAP_ALL_ACCESS, 0, 0, (SIZE_T)bytes);
	if (p == NULL) {
		px_shm_close(s);
		return false;
	}
	if (bytes == 0) {
		MEMORY_BASIC_INFORMATION mbi;
		if (VirtualQuery(p, &mbi, sizeof(mbi)) != 0) {
			s->bytes = (uint64_t)mbi.RegionSize;
		}
	}
	s->ptr = (uint8_t *)p;
#else
	if (bytes == 0) {
		struct stat sb;
		if (fstat((int)handle, &sb) != 0 || sb.st_size <= 0) {
			px_shm_close(s);
			return false;
		}
		s->bytes = (uint64_t)sb.st_size;
	}
	void *p = mmap(NULL, (size_t)s->bytes, PROT_READ | PROT_WRITE, MAP_SHARED, (int)handle, 0);
	if (p == MAP_FAILED) {
		px_shm_close(s);
		return false;
	}
	s->ptr = (uint8_t *)p;
#endif
	return true;
}


/*
 *
 * State.
 *
 */

struct px_pending
{
	bool used;
	bool done;
	uint32_t request_id;
	uint32_t type; //!< request type (the reply is type | REPLY_BIT)
	int32_t result;
	uint32_t reply_bytes;
	uint8_t reply[CONV_HOST_WIRE_MAX_PAYLOAD];
	uint64_t handle; //!< a pulled handle the reply carried (job blob); OS_NATIVE_HANDLE_INVALID = none
};

struct px_image
{
	bool used;
	struct xrt_conv_image img; //!< the service's view (cpu_ptr / handle are the service's)
	bool pushed;               //!< REGISTER_IMAGE accepted by this incarnation
	uint64_t scratch_off;      //!< CPU: place in the lane scratch
	uint64_t scratch_len;
};

struct px_output
{
	bool used;
	uint64_t stream;
	uint32_t index; //!< host-chosen
	uint32_t role;  //!< CONV_HOST_WIRE_OUT_*
	uint32_t request_id;
	struct xrt_conv_image img;
	uint64_t shm_offset;
	struct px_shm shm;   //!< CPU: the host's section, mapped
	void *gpu_ctx;       //!< GPU: opened by gpu->open_output
	uint64_t gpu_handle; //!< pulled, not yet opened (worker opens it)
};

struct px_sync
{
	bool used;
	uint32_t index;
	uint32_t kind;
	uint64_t handle; //!< pulled, not yet opened
	void *fence;     //!< gpu->open_fence
};

struct px_stream
{
	bool used;
	uint64_t id; //!< service id (cmd->stream)
	uint32_t cap_id;
	uint32_t out_w, out_h;      //!< extent the current output set was allocated for (0 = none)
	bool out_cpu;               //!< the current set was asked for as CPU outputs
	uint32_t out_request_id;    //!< the ALLOC_OUTPUTS whose set is current
	uint32_t warned_stages;     //!< PX_STAGE_* already WARNed for this stream (one each)
	bool desc_cached;
	uint32_t desc_w, desc_h;
	struct xrt_conv_output_desc desc;
};

struct proxy
{
	struct conv_host base;
	struct conv_host_proxy_config cfg;
	char provider_id[CONV_HOST_WIRE_TAG_MAX];
	char provider_binary[1024];
	char host_exe[1024];
	char log_path[1024];
	bool log_announced; //!< the log path's one WARN line was written (supervisor thread only)
	struct conv_host_proxy_gpu_ops gpu;
	bool have_gpu;

	struct os_mutex m;
	struct os_cond cond;      //!< state changes (replies, running, loss, queue)
	struct os_mutex send_mtx; //!< leaf: one sender on the channel

	/* Supervisor. */
	struct conv_supervisor sup;
	struct os_thread sup_thread;
	bool sup_started;
	bool stop;          //!< destroy requested
	bool breach;        //!< watchdog breach to report
	bool chan_broken;   //!< reader saw the channel break
	uint32_t broken_mark; //!< epoch + 1 of the incarnation whose channel broke (0 = none): it is down
	bool hello_ok;      //!< accepted hello, bring-up pending
	uint32_t hello_caps;
	bool ever_lost;     //!< a LOST was raised (RESTORED owed at the next bring-up)
	bool restart_owed;  //!< an abnormal loss: respawn after the backoff even with no command queued
	bool want_describe; //!< no cached describe: spawn once to describe (conv_host_proxy_request_describe)
	bool luid_restart;  //!< the adapter LUID or the bound binary changed under a live host: close + respawn it
	bool luid_kill_sent; //!< ... and the supervisor thread already ended it (exit 20)
	bool idle_restart;   //!< conv_host_proxy_restart_when_idle: close + respawn this incarnation once idle
	uint64_t spawned_luid; //!< --adapter-luid the current / last host was given
	uint64_t hello_luid;   //!< the adapter the host says it opened
	bool status_known;
	struct xrt_conv_provider_status provider_status;
	struct xrt_component_license_state license; //!< the host's last LICENSE_STATE (zero = not_applicable)
	uint32_t raised_terminal; //!< supervisor FAILED already reported (by its failed_at_ns)
	uint64_t raised_terminal_at;
	uint64_t next_maintenance_ns;
	bool maintenance_held; //!< the last probe's answer (logged on change)
	/*! #2793: no spawn until the owner re-read the provider's row (it changed
	 *  or went away under the maintenance mutex, or it is gone). Folded into
	 *  the supervisor's maintenance gate. */
	bool reg_pending;
	uint32_t reg_gen; //!< bumped by every owner write of reg_pending (a late "stale" answer loses)
	/*! #2798: the exit code of the last host start the supervisor latched as a
	 *  terminal refusal (16 = probe declined, 10, 11, ...); 0 = none. Kept
	 *  across a retry, cleared when a host comes up or the registration is
	 *  rebound (conv_host_ops::get_load_failure). */
	int32_t load_failure;

	/* The current incarnation. */
	uint32_t epoch;
	bool running; //!< bring-up done: describe cached, lane open
	struct os_process *proc;
	struct os_channel *ch;
	struct os_thread reader;
	bool reader_started;
	bool reader_stop;
	long host_pid;

	/* [C] caches (survive incarnations; replaced by each bring-up). */
	bool described;
	uint64_t generation; //!< bumped at every bring-up and STATE_CHANGED(0)
	uint32_t cap_count;
	struct xrt_conv_capability caps[XRT_CONV_MAX_CAPABILITIES];
	struct xrt_conv_state states[XRT_CONV_MAX_CAPABILITIES];
	bool redescribe;
	struct conv_host_heartbeat hb_host; //!< the host's last heartbeat (diagnostics)

	/* Requests. */
	uint32_t next_request_id;
	struct px_pending pending[PX_MAX_PENDING];

	/* Tables (per incarnation; cleared on loss). */
	struct px_image images[PX_MAX_IMAGES];
	struct px_stream streams[PX_MAX_STREAMS];
	struct px_output outputs[PX_MAX_OUTPUTS];
	struct px_sync syncs[PX_MAX_SYNCS];
	uint64_t next_stream_id;

	/* Lane (worker only once running). */
	struct px_shm lane;
	struct u_shm_ring submit_ring, complete_ring;
	struct os_wake wake_to_host, wake_from_host;
	bool wakes_open;
	uint64_t scratch_base, scratch_bytes;
	uint64_t seq;

	/* Command queue + worker. */
	struct conv_host_cmd *head, *tail;
	uint32_t queued;
	struct os_thread worker;
	bool worker_started;
	uint32_t open_streams;
	bool in_flight;
	uint32_t cur_op, cur_cap;
	uint64_t cur_since_ns;
	uint64_t calls_total;

	/* The job in flight (JOB_PROGRESS routing). */
	uint64_t next_job_id;
	uint64_t cur_job_id;
	const struct xrt_conv_job_control *cur_job_ctl;
};

static inline struct proxy *
px(struct conv_host *h)
{
	return (struct proxy *)h;
}


/*
 *
 * Channel.
 *
 */

/*!
 * Send one frame. @p handles are THIS process's handles: on Windows they are
 * duplicated into the host and their host values written into the frame; on
 * POSIX they ride as SCM_RIGHTS. Borrowed either way.
 */
static bool
px_send(struct proxy *p,
        uint32_t type,
        uint32_t request_id,
        const void *payload,
        uint32_t bytes,
        const uint64_t *handles,
        uint32_t handle_count)
{
	if (bytes > CONV_HOST_WIRE_MAX_PAYLOAD || handle_count > CONV_HOST_WIRE_MAX_HANDLES) {
		return false;
	}
	uint8_t buf[sizeof(struct conv_host_wire_frame) + CONV_HOST_WIRE_MAX_PAYLOAD];
	struct conv_host_wire_frame f;
	memset(&f, 0, sizeof(f));
	f.magic = CONV_HOST_WIRE_MAGIC;
	f.type = type;
	f.payload_bytes = bytes;
	f.request_id = request_id;
	f.handle_count = handle_count;

	os_mutex_lock(&p->m);
	struct os_channel *ch = p->ch;
	struct os_process *proc = p->proc;
	os_mutex_unlock(&p->m);
	if (ch == NULL || proc == NULL) {
		return false;
	}
	os_mutex_lock(&p->send_mtx);
#ifdef XRT_OS_WINDOWS
	for (uint32_t i = 0; i < handle_count; i++) {
		uint64_t remote = 0;
		if (os_process_dup_to_child(proc, handles[i], &remote) != 0) {
			os_mutex_unlock(&p->send_mtx);
			return false;
		}
		f.handles[i] = remote;
	}
	const uint64_t *fds = NULL;
	const uint32_t nfds = 0;
#else
	const uint64_t *fds = handles;
	const uint32_t nfds = handle_count;
#endif
	memcpy(buf, &f, sizeof(f));
	if (bytes > 0) {
		memcpy(buf + sizeof(f), payload, bytes);
	}
	const int r = os_channel_send(ch, buf, sizeof(f) + bytes, fds, nfds);
	os_mutex_unlock(&p->send_mtx);
	return r == 0;
}

static struct px_pending *
pending_find_locked(struct proxy *p, uint32_t request_id)
{
	for (uint32_t i = 0; i < PX_MAX_PENDING; i++) {
		if (p->pending[i].used && p->pending[i].request_id == request_id) {
			return &p->pending[i];
		}
	}
	return NULL;
}

/*!
 * Send a request and wait for its reply (copied into @p reply, at most
 * @p reply_size). Returns the reply's result field (offset 8 of every reply
 * payload), XRT_ERROR_IPC_FAILURE when the host went away (the epoch moved) or
 * the channel failed, XRT_TIMEOUT after @p timeout_ms (0 = wait for ever,
 * still ended by a loss). @p cancel, polled every slice, sends CANCEL once.
 * Never call it on the reader thread.
 */
static xrt_result_t
px_request(struct proxy *p,
           uint32_t type,
           const void *payload,
           uint32_t bytes,
           const uint64_t *handles,
           uint32_t handle_count,
           void *reply,
           uint32_t reply_size,
           uint32_t timeout_ms,
           bool (*cancel)(void *),
           void *cancel_ctx,
           uint32_t *out_request_id,
           uint64_t cancel_job_id,
           uint64_t *out_handle)
{
	if (out_handle != NULL) {
		*out_handle = OS_NATIVE_HANDLE_INVALID;
	}
	os_mutex_lock(&p->m);
	if (p->proc == NULL || p->ch == NULL) {
		os_mutex_unlock(&p->m);
		return XRT_ERROR_IPC_FAILURE;
	}
	struct px_pending *pd = NULL;
	for (uint32_t i = 0; i < PX_MAX_PENDING; i++) {
		if (!p->pending[i].used) {
			pd = &p->pending[i];
			break;
		}
	}
	if (pd == NULL) {
		os_mutex_unlock(&p->m);
		return XRT_ERROR_IPC_FAILURE;
	}
	const uint32_t epoch = p->epoch;
	if (++p->next_request_id == 0) {
		p->next_request_id = 1;
	}
	const uint32_t rid = p->next_request_id;
	memset(pd, 0, sizeof(*pd));
	pd->used = true;
	pd->request_id = rid;
	pd->type = type;
	pd->handle = OS_NATIVE_HANDLE_INVALID;
	if (out_request_id != NULL) {
		*out_request_id = rid;
	}
	os_mutex_unlock(&p->m);

	if (!px_send(p, type, rid, payload, bytes, handles, handle_count)) {
		os_mutex_lock(&p->m);
		pd->used = false;
		p->chan_broken = p->epoch == epoch ? true : p->chan_broken;
		os_cond_broadcast(&p->cond);
		os_mutex_unlock(&p->m);
		return XRT_ERROR_IPC_FAILURE;
	}

	const uint64_t deadline = timeout_ms != 0 ? now_ns() + (uint64_t)timeout_ms * 1000000ull : 0;
	bool cancel_sent = false;
	xrt_result_t r = XRT_TIMEOUT;
	os_mutex_lock(&p->m);
	for (;;) {
		if (pd->done) {
			r = (xrt_result_t)pd->result;
			if (out_handle != NULL) {
				*out_handle = pd->handle;
				pd->handle = OS_NATIVE_HANDLE_INVALID;
			}
			if (reply != NULL && reply_size > 0) {
				const uint32_t n = pd->reply_bytes < reply_size ? pd->reply_bytes : reply_size;
				memset(reply, 0, reply_size);
				memcpy(reply, pd->reply, n);
			}
			break;
		}
		if (p->epoch != epoch) {
			r = XRT_ERROR_IPC_FAILURE;
			break;
		}
		if (deadline != 0 && now_ns() >= deadline) {
			r = XRT_TIMEOUT;
			break;
		}
		if (cancel != NULL && !cancel_sent) {
			os_mutex_unlock(&p->m);
			const bool c = cancel(cancel_ctx);
			if (c && cancel_job_id != 0) {
				struct conv_host_wire_job_ref jr;
				conv_host_wire_init(&jr, sizeof(jr));
				jr.job_id = cancel_job_id;
				(void)px_send(p, CONV_HOST_MSG_JOB_CANCEL, 0, &jr, sizeof(jr), NULL, 0);
				cancel_sent = true;
			} else if (c) {
				struct conv_host_wire_cancel cw;
				conv_host_wire_init(&cw, sizeof(cw));
				cw.request_id = rid;
				(void)px_send(p, CONV_HOST_MSG_CANCEL, 0, &cw, sizeof(cw), NULL, 0);
				cancel_sent = true;
			}
			os_mutex_lock(&p->m);
			continue;
		}
		os_cond_wait_timeout_ns(&p->cond, &p->m, (uint64_t)PX_SLICE_MS * 1000000ull);
	}
	if (pd->handle != OS_NATIVE_HANDLE_INVALID) {
		os_native_handle_close(pd->handle); // nobody asked for it
		pd->handle = OS_NATIVE_HANDLE_INVALID;
	}
	pd->used = false;
	os_mutex_unlock(&p->m);
	return r;
}

//! Read the result field of a reply payload (offset 8, every reply type).
static int32_t
reply_result(const uint8_t *payload, uint32_t bytes)
{
	int32_t r = (int32_t)XRT_ERROR_IPC_FAILURE;
	if (bytes >= 12) {
		memcpy(&r, payload + 8, sizeof(r));
	}
	return r;
}


/*
 *
 * Reader thread (one per incarnation): replies + the host's unsolicited messages.
 *
 */

/*!
 * Pull a handle the host announced (Windows: its value; POSIX: the fd that
 * arrived). The host OWNS every handle it announces and closes it itself: the
 * output fence (announced once, reused for its lifetime), each output texture
 * (until conv_host_d3d11_free_image) and each job blob (until JOB_RELEASE or
 * its kept-blob eviction). So this is a copy, never a transfer: the duplicate
 * is ours to close on release and the host's handle must stay open. Pulling
 * with DUPLICATE_CLOSE_SOURCE closed the host's copy, and the host then handed
 * its providers dead (soon recycled) handle values: every out-of-process
 * provider's OpenSharedResource1 on its own output failed with E_INVALIDARG
 * on real hardware (win box, 2026-10-15), and free_image double-closed.
 */
static uint64_t
pull_handle(struct proxy *p, const struct conv_host_wire_frame *f, const uint64_t *fds, uint32_t nfds, uint32_t i)
{
#ifdef XRT_OS_WINDOWS
	(void)fds;
	(void)nfds;
	if (i >= f->handle_count || p->proc == NULL) {
		return OS_NATIVE_HANDLE_INVALID;
	}
	uint64_t local = OS_NATIVE_HANDLE_INVALID;
	if (os_process_dup_from_child(p->proc, f->handles[i], /*close_source=*/false, &local) != 0) {
		return OS_NATIVE_HANDLE_INVALID;
	}
	return local;
#else
	(void)p;
	(void)f;
	return i < nfds ? fds[i] : OS_NATIVE_HANDLE_INVALID;
#endif
}

static void
handle_hello(struct proxy *p, const uint8_t *payload, uint32_t bytes)
{
	struct conv_host_wire_hello h;
	struct conv_host_wire_hello_ack ack;
	conv_host_wire_init(&ack, sizeof(ack));
	conv_host_wire_set_str(ack.git_tag, sizeof(ack.git_tag), u_git_tag);
	uint32_t reject = CONV_HOST_REJECT_NONE;
	if (!conv_host_wire_receive(&h, sizeof(h), payload, bytes)) {
		reject = CONV_HOST_REJECT_FAMILY;
	} else if (strncmp(h.git_tag, u_git_tag, sizeof(h.git_tag)) != 0) {
		reject = CONV_HOST_REJECT_GIT_TAG;
	} else if (strncmp(h.provider_id, p->provider_id, sizeof(h.provider_id)) != 0) {
		reject = CONV_HOST_REJECT_PROVIDER;
	} else if (p->proc != NULL && (long)h.host_pid != os_process_pid(p->proc)) {
		reject = CONV_HOST_REJECT_PEER;
	}
	ack.accepted = reject == CONV_HOST_REJECT_NONE ? 1u : 0u;
	ack.reject_reason = reject;
	(void)px_send(p, CONV_HOST_MSG_HELLO_ACK, 0, &ack, sizeof(ack), NULL, 0);
	if (reject != CONV_HOST_REJECT_NONE) {
		U_LOG_W("[conv:%s] host hello rejected (reason %u; host tag '%.64s', ours '%s')", p->provider_id, reject,
		        h.git_tag, u_git_tag);
	}
	os_mutex_lock(&p->m);
	conv_supervisor_hello(&p->sup, now_ns(), reject == CONV_HOST_REJECT_NONE);
	if (reject == CONV_HOST_REJECT_NONE) {
		p->load_failure = 0; // a host is up: whatever an earlier start reported is over
		p->hello_ok = true;
		p->hello_caps = h.capability_count;
		p->hello_luid = h.adapter_luid;
		if (p->spawned_luid != 0 && h.adapter_luid != 0 && h.adapter_luid != p->spawned_luid) {
			U_LOG_W("[conv:%s] host opened adapter %llx, not the %llx it was given", p->provider_id,
			        (unsigned long long)h.adapter_luid, (unsigned long long)p->spawned_luid);
		}
	}
	os_cond_broadcast(&p->cond);
	os_mutex_unlock(&p->m);
}

static void
handle_output_image(struct proxy *p,
                    const struct conv_host_wire_frame *f,
                    const uint8_t *payload,
                    uint32_t bytes,
                    const uint64_t *fds,
                    uint32_t nfds)
{
	struct conv_host_wire_output_image oi;
	if (!conv_host_wire_receive(&oi, sizeof(oi), payload, bytes) || oi.role >= CONV_HOST_WIRE_OUT_COUNT) {
		return;
	}
	const uint64_t h = pull_handle(p, f, fds, nfds, 0);
	struct px_output o;
	memset(&o, 0, sizeof(o));
	o.used = true;
	o.stream = oi.stream;
	o.index = oi.index;
	o.role = oi.role;
	o.request_id = f->request_id;
	o.shm.handle = OS_NATIVE_HANDLE_INVALID;
	o.gpu_handle = OS_NATIVE_HANDLE_INVALID;
	xrt_conv_wire_unpack_image(&oi.image, &o.img, NULL, &o.shm_offset);
	if (o.img.memory_kind == XRT_CONV_MEM_CPU) {
		if (h == OS_NATIVE_HANDLE_INVALID || !px_shm_map(&o.shm, h, 0) ||
		    o.shm_offset + o.img.byte_size > o.shm.bytes) {
			px_shm_close(&o.shm);
			U_LOG_W("[conv:%s] host output %u: unusable CPU section", p->provider_id, oi.index);
			return;
		}
	} else if (conv_host_wire_image_by_id(o.img.memory_kind)) {
		// macOS lane: no descriptor rides the frame; the ID does (conv_host_wire.h).
		os_native_handle_close(h);
		o.gpu_handle = o.shm_offset != 0 ? o.shm_offset : OS_NATIVE_HANDLE_INVALID;
		o.shm_offset = 0;
	} else {
		o.gpu_handle = h; // opened by the worker (gpu ops run there)
	}
	os_mutex_lock(&p->m);
	struct px_output *slot = NULL;
	for (uint32_t i = 0; i < PX_MAX_OUTPUTS && slot == NULL; i++) {
		if (!p->outputs[i].used) {
			slot = &p->outputs[i];
		}
	}
	if (slot != NULL) {
		*slot = o;
	}
	os_mutex_unlock(&p->m);
	if (slot == NULL) {
		px_shm_close(&o.shm);
		if (!conv_host_wire_image_by_id(o.img.memory_kind)) {
			os_native_handle_close(o.gpu_handle);
		}
	}
}

static void
handle_sync(struct proxy *p,
            const struct conv_host_wire_frame *f,
            const uint8_t *payload,
            uint32_t bytes,
            const uint64_t *fds,
            uint32_t nfds)
{
	struct conv_host_wire_sync s;
	if (!conv_host_wire_receive(&s, sizeof(s), payload, bytes)) {
		return;
	}
	const uint64_t h = pull_handle(p, f, fds, nfds, 0);
	os_mutex_lock(&p->m);
	struct px_sync *slot = NULL;
	for (uint32_t i = 0; i < PX_MAX_SYNCS && slot == NULL; i++) {
		if (!p->syncs[i].used) {
			slot = &p->syncs[i];
		}
	}
	if (slot != NULL) {
		memset(slot, 0, sizeof(*slot));
		slot->used = true;
		slot->index = s.index;
		slot->kind = s.kind;
		slot->handle = h;
	}
	os_mutex_unlock(&p->m);
	if (slot == NULL) {
		os_native_handle_close(h);
	}
}

static void
handle_frame(struct proxy *p,
             const struct conv_host_wire_frame *f,
             const uint8_t *payload,
             const uint64_t *fds,
             uint32_t nfds)
{
	const uint32_t bytes = f->payload_bytes;
	if ((f->type & CONV_HOST_MSG_REPLY_BIT) != 0) {
		const bool has_handle = f->handle_count > 0 || nfds > 0;
		const uint64_t h = has_handle ? pull_handle(p, f, fds, nfds, 0) : OS_NATIVE_HANDLE_INVALID;
		bool kept = false;
		os_mutex_lock(&p->m);
		struct px_pending *pd = pending_find_locked(p, f->request_id);
		if (pd != NULL && (pd->type | CONV_HOST_MSG_REPLY_BIT) == f->type) {
			pd->reply_bytes = bytes;
			memcpy(pd->reply, payload, bytes);
			pd->result = reply_result(payload, bytes);
			pd->handle = h;
			kept = true;
			pd->done = true;
			os_cond_broadcast(&p->cond);
		}
		os_mutex_unlock(&p->m);
		if (!kept && h != OS_NATIVE_HANDLE_INVALID) {
			os_native_handle_close(h);
		}
		for (uint32_t i = 1; i < nfds; i++) {
			os_native_handle_close(fds[i]);
		}
		return;
	}
	switch (f->type) {
	case CONV_HOST_MSG_HELLO: handle_hello(p, payload, bytes); break;
	case CONV_HOST_MSG_LOG: {
		struct conv_host_wire_log lg;
		if (conv_host_wire_receive(&lg, sizeof(lg), payload, bytes)) {
			lg.text[sizeof(lg.text) - 1] = '\0';
			U_LOG((enum u_logging_level)(lg.level <= U_LOGGING_ERROR ? lg.level : U_LOGGING_ERROR),
			      "[conv:%s] %s", p->provider_id, lg.text);
		}
		break;
	}
	case CONV_HOST_MSG_HEARTBEAT: {
		struct conv_host_wire_heartbeat hb;
		if (conv_host_wire_receive(&hb, sizeof(hb), payload, bytes)) {
			os_mutex_lock(&p->m);
			conv_supervisor_heartbeat(&p->sup, now_ns());
			p->hb_host.in_flight = hb.in_flight;
			p->hb_host.queued = hb.queued;
			p->hb_host.calls_total = hb.calls_total;
			p->hb_host.exec_threads = hb.exec_threads;
			os_mutex_unlock(&p->m);
		}
		break;
	}
	case CONV_HOST_MSG_STATE_CHANGED: {
		struct conv_host_wire_state_changed sc;
		if (conv_host_wire_receive(&sc, sizeof(sc), payload, bytes)) {
			os_mutex_lock(&p->m);
			if (sc.cap_id == 0) {
				p->redescribe = true; // the supervisor thread re-DESCRIBEs
				os_cond_broadcast(&p->cond);
			} else {
				for (uint32_t i = 0; i < p->cap_count; i++) {
					if (p->caps[i].cap_id == sc.cap_id) {
						conv_host_wire_unpack_state(&sc.state, &p->states[i]);
					}
				}
			}
			os_mutex_unlock(&p->m);
		}
		break;
	}
	case CONV_HOST_MSG_LICENSE_STATE: {
		// ADR-054 N5: what the provider says about its licence, for showing.
		// Selection needs nothing from it: the host already reports the
		// capabilities UNLICENSED through get_state.
		struct conv_host_wire_license lw;
		if (conv_host_wire_receive(&lw, sizeof(lw), payload, bytes)) {
			struct xrt_component_license_state lic;
			conv_host_wire_unpack_license(&lw, &lic);
			os_mutex_lock(&p->m);
			const bool changed = p->license.state != lic.state;
			p->license = lic;
			os_mutex_unlock(&p->m);
			if (changed) {
				U_LOG_W("[conv:%s] licence: %s", p->provider_id,
				        xrt_component_license_state_str(lic.state));
			}
		}
		break;
	}
	case CONV_HOST_MSG_OUTPUT_IMAGE: handle_output_image(p, f, payload, bytes, fds, nfds); return;
	case CONV_HOST_MSG_SYNC: handle_sync(p, f, payload, bytes, fds, nfds); return;
	case CONV_HOST_MSG_JOB_PROGRESS: {
		struct conv_host_wire_job_progress jp;
		if (conv_host_wire_receive(&jp, sizeof(jp), payload, bytes)) {
			jp.stage[sizeof(jp.stage) - 1] = '\0';
			os_mutex_lock(&p->m);
			const struct xrt_conv_job_control *ctl = jp.job_id == p->cur_job_id ? p->cur_job_ctl : NULL;
			os_mutex_unlock(&p->m);
			// The worker is blocked in this job's request: ctl outlives the call.
			if (ctl != NULL && ctl->progress != NULL) {
				ctl->progress(ctl->ctx, jp.fraction, jp.stage);
			}
		}
		break;
	}
	default: break; // anything newer: ignored
	}
	for (uint32_t i = 0; i < nfds; i++) {
		os_native_handle_close(fds[i]);
	}
}

static void *
reader_main(void *ptr)
{
	struct proxy *p = (struct proxy *)ptr;
	uint8_t payload[CONV_HOST_WIRE_MAX_PAYLOAD];
	for (;;) {
		os_mutex_lock(&p->m);
		const bool stop = p->reader_stop;
		struct os_channel *ch = p->ch;
		os_mutex_unlock(&p->m);
		if (stop || ch == NULL) {
			break;
		}
		struct conv_host_wire_frame f;
		uint64_t fds[CONV_HOST_WIRE_MAX_HANDLES];
		uint32_t nfds = CONV_HOST_WIRE_MAX_HANDLES;
		int r = os_channel_recv(ch, &f, sizeof(f), fds, &nfds, 100);
		if (r == 0) {
			continue;
		}
		bool ok = r == 1 && conv_host_wire_frame_valid(&f);
		if (ok && f.payload_bytes > 0) {
			uint32_t none = 0;
			ok = os_channel_recv(ch, payload, f.payload_bytes, NULL, &none, 1000) == 1;
		}
		if (!ok) {
			for (uint32_t i = 0; r == 1 && i < nfds; i++) {
				os_native_handle_close(fds[i]);
			}
			os_mutex_lock(&p->m);
			if (!p->reader_stop) {
				p->chan_broken = true;
				p->broken_mark = p->epoch + 1u; // closed, desynced or a malformed frame: the peer is gone or hostile
				// No reply can come any more: fail every waiter now, not at its timeout.
				for (uint32_t i = 0; i < PX_MAX_PENDING; i++) {
					if (p->pending[i].used && !p->pending[i].done) {
						p->pending[i].done = true;
						p->pending[i].result = (int32_t)XRT_ERROR_IPC_FAILURE;
						p->pending[i].reply_bytes = 0;
					}
				}
			}
			os_cond_broadcast(&p->cond);
			os_mutex_unlock(&p->m);
			break;
		}
		handle_frame(p, &f, payload, fds, nfds);
	}
	return NULL;
}


/*
 *
 * Bring-up and loss (supervisor thread).
 *
 */

static void
lane_close(struct proxy *p)
{
	if (p->wakes_open) {
		os_wake_destroy(&p->wake_to_host);
		os_wake_destroy(&p->wake_from_host);
		p->wakes_open = false;
	}
	px_shm_close(&p->lane);
	memset(&p->submit_ring, 0, sizeof(p->submit_ring));
	memset(&p->complete_ring, 0, sizeof(p->complete_ring));
}

static bool
lane_open(struct proxy *p)
{
	const uint32_t sub_bytes = (uint32_t)sizeof(struct conv_host_wire_submit_record);
	const uint32_t com_bytes = (uint32_t)sizeof(struct conv_host_wire_complete_record);
	const size_t sub_ring = u_shm_ring_bytes(sub_bytes, CONV_HOST_WIRE_RING_CAPACITY);
	const size_t com_ring = u_shm_ring_bytes(com_bytes, CONV_HOST_WIRE_RING_CAPACITY);
	if (sub_ring == 0 || com_ring == 0) {
		return false;
	}
	const uint64_t scratch_at = ((uint64_t)sub_ring + com_ring + PX_ALIGN - 1) & ~(PX_ALIGN - 1);
	const uint64_t scratch = p->cfg.scratch_bytes != 0 ? p->cfg.scratch_bytes : PX_SCRATCH_DEFAULT;
	if (!px_shm_create(&p->lane, scratch_at + scratch)) {
		U_LOG_W("[conv:%s] could not create the lane section (%llu bytes)", p->provider_id,
		        (unsigned long long)(scratch_at + scratch));
		return false;
	}
	if (!u_shm_ring_init(&p->submit_ring, p->lane.ptr, sub_ring, sub_bytes, CONV_HOST_WIRE_RING_CAPACITY) ||
	    !u_shm_ring_init(&p->complete_ring, p->lane.ptr + sub_ring, com_ring, com_bytes,
	                     CONV_HOST_WIRE_RING_CAPACITY)) {
		lane_close(p);
		return false;
	}
	p->scratch_base = scratch_at;
	p->scratch_bytes = scratch;
	uint64_t remote_to = OS_NATIVE_HANDLE_INVALID, remote_from = OS_NATIVE_HANDLE_INVALID;
	if (os_wake_create_pair(&p->wake_to_host, &remote_to) != 0) {
		lane_close(p);
		return false;
	}
	if (os_wake_create_pair(&p->wake_from_host, &remote_from) != 0) {
		os_wake_destroy(&p->wake_to_host);
#ifndef XRT_OS_WINDOWS
		os_native_handle_close(remote_to);
#endif
		lane_close(p);
		return false;
	}
	p->wakes_open = true;

	struct conv_host_wire_lane_open lo;
	conv_host_wire_init(&lo, sizeof(lo));
	lo.lane = 0;
	lo.lane_kind = CONV_HOST_LANE_STREAM;
	lo.ring_capacity = CONV_HOST_WIRE_RING_CAPACITY;
	lo.submit_record_bytes = sub_bytes;
	lo.complete_record_bytes = com_bytes;
	lo.shm_bytes = p->lane.bytes;
	lo.submit_ring_offset = 0;
	lo.complete_ring_offset = sub_ring;
	const uint64_t hs[3] = {p->lane.handle, remote_to, remote_from};
	struct conv_host_wire_status st;
	const xrt_result_t r = px_request(p, CONV_HOST_MSG_LANE_OPEN, &lo, sizeof(lo), hs, 3, &st, sizeof(st),
	                                  PX_REQUEST_TIMEOUT_MS, NULL, NULL, NULL, 0, NULL);
#ifndef XRT_OS_WINDOWS
	// POSIX: the host has its own copies now (SCM_RIGHTS); Windows: the remote
	// end IS our local event (os_wake_create_pair), nothing extra to close.
	os_native_handle_close(remote_to);
	os_native_handle_close(remote_from);
#endif
	if (r != XRT_SUCCESS) {
		lane_close(p);
		return false;
	}
	p->seq = 0;
	return true;
}

//! DESCRIBE every capability and GET_STATE each (no lock held).
static bool
describe_all(struct proxy *p, uint32_t count)
{
	if (count > XRT_CONV_MAX_CAPABILITIES) {
		count = XRT_CONV_MAX_CAPABILITIES;
	}
	struct xrt_conv_capability caps[XRT_CONV_MAX_CAPABILITIES];
	struct xrt_conv_state states[XRT_CONV_MAX_CAPABILITIES];
	memset(states, 0, sizeof(states));
	uint32_t n = 0;
	for (uint32_t i = 0; i < count; i++) {
		struct conv_host_wire_index req;
		conv_host_wire_init(&req, sizeof(req));
		req.index = i;
		struct conv_host_wire_describe_reply rep;
		if (px_request(p, CONV_HOST_MSG_DESCRIBE, &req, sizeof(req), NULL, 0, &rep, sizeof(rep),
		               PX_REQUEST_TIMEOUT_MS, NULL, NULL, NULL, 0, NULL) != XRT_SUCCESS) {
			return false;
		}
		if (i == 0 && rep.count < count) {
			count = rep.count;
		}
		conv_host_wire_unpack_capability(&rep.capability, &caps[n]);
		states[n].struct_size = (uint32_t)sizeof(states[n]);
		n++;
	}
	for (uint32_t i = 0; i < n; i++) {
		struct conv_host_wire_cap_request req;
		conv_host_wire_init(&req, sizeof(req));
		req.cap_id = caps[i].cap_id;
		struct conv_host_wire_state_reply rep;
		if (px_request(p, CONV_HOST_MSG_GET_STATE, &req, sizeof(req), NULL, 0, &rep, sizeof(rep),
		               PX_REQUEST_TIMEOUT_MS, NULL, NULL, NULL, 0, NULL) == XRT_SUCCESS) {
			conv_host_wire_unpack_state(&rep.state, &states[i]);
		} else {
			states[i].state = XRT_CONV_STATE_INSTALLED;
		}
	}
	os_mutex_lock(&p->m);
	memcpy(p->caps, caps, sizeof(caps[0]) * n);
	memcpy(p->states, states, sizeof(states[0]) * n);
	p->cap_count = n;
	p->described = true;
	p->generation++;
	os_mutex_unlock(&p->m);
	return true;
}

//! After an accepted hello: describe, open the lane, go RUNNING (supervisor thread).
//! GET_PROVIDER_STATUS: the FALLBACK flag, platform state and hint, cached for the registry.
static void
fetch_provider_status(struct proxy *p)
{
	struct conv_host_wire_index q;
	conv_host_wire_init(&q, sizeof(q));
	struct conv_host_wire_provider_status rep;
	const xrt_result_t r = px_request(p, CONV_HOST_MSG_GET_PROVIDER_STATUS, &q, sizeof(q), NULL, 0, &rep,
	                                  sizeof(rep), PX_REQUEST_TIMEOUT_MS, NULL, NULL, NULL, 0, NULL);
	os_mutex_lock(&p->m);
	if (r == XRT_SUCCESS && rep.reported != 0) {
		memset(&p->provider_status, 0, sizeof(p->provider_status));
		p->provider_status.struct_size = (uint32_t)sizeof(p->provider_status);
		p->provider_status.state = rep.state;
		p->provider_status.flags = rep.flags;
		conv_host_wire_set_str(p->provider_status.hint, sizeof(p->provider_status.hint), rep.hint);
		p->status_known = true;
	} else if (r == XRT_SUCCESS) {
		p->status_known = false; // the provider reports none
	}
	os_mutex_unlock(&p->m);
}

static void
bring_up(struct proxy *p, uint32_t caps)
{
	fetch_provider_status(p); // before the describe: the core reads both at the generation bump
	if (!describe_all(p, caps) || !lane_open(p)) {
		// Usually the host died under the bring-up (killed, out of memory):
		// take the broken-channel path, which waits for its REAL exit code
		// before killing anything (no exit-30 kill of a host already going).
		os_mutex_lock(&p->m);
		p->chan_broken = true;
		p->broken_mark = p->epoch + 1u;
		os_cond_broadcast(&p->cond);
		os_mutex_unlock(&p->m);
		return;
	}
	os_mutex_lock(&p->m);
	p->running = true;
	p->restart_owed = false;
	p->want_describe = false;
	const bool restored = p->ever_lost;
	const uint32_t epoch = p->epoch;
	os_cond_broadcast(&p->cond);
	os_mutex_unlock(&p->m);
	U_LOG_W("[conv:%s] host pid %ld up (epoch %u, %u capabilities)", p->provider_id, p->host_pid, epoch,
	        p->cap_count);
	if (restored) {
		conv_host_raise_event(&p->base, CONV_HOST_EV_RESTORED, 0);
	}
}

static void
clear_tables_locked(struct proxy *p, struct px_output *dead_outputs, struct px_sync *dead_syncs)
{
	memset(p->images, 0, sizeof(p->images));
	memset(p->streams, 0, sizeof(p->streams));
	memcpy(dead_outputs, p->outputs, sizeof(p->outputs));
	memcpy(dead_syncs, p->syncs, sizeof(p->syncs));
	memset(p->outputs, 0, sizeof(p->outputs));
	memset(p->syncs, 0, sizeof(p->syncs));
	p->open_streams = 0;
}

static void
release_outputs(struct proxy *p, struct px_output *outs, uint32_t n, struct px_sync *syncs, uint32_t ns)
{
	for (uint32_t i = 0; i < n; i++) {
		if (!outs[i].used) {
			continue;
		}
		px_shm_close(&outs[i].shm);
		if (outs[i].gpu_ctx != NULL && p->have_gpu) {
			p->gpu.close_output(p->gpu.ud, outs[i].gpu_ctx);
		}
		if (outs[i].gpu_handle != OS_NATIVE_HANDLE_INVALID && outs[i].gpu_handle != 0 &&
		    !conv_host_wire_image_by_id(outs[i].img.memory_kind)) {
			os_native_handle_close(outs[i].gpu_handle); // an ID (macOS lane) is no descriptor
		}
	}
	for (uint32_t i = 0; i < ns; i++) {
		if (!syncs[i].used) {
			continue;
		}
		if (syncs[i].fence != NULL && p->have_gpu) {
			p->gpu.close_fence(p->gpu.ud, syncs[i].fence);
		}
		if (syncs[i].handle != OS_NATIVE_HANDLE_INVALID && syncs[i].handle != 0) {
			os_native_handle_close(syncs[i].handle);
		}
	}
}

/*!
 * The host process is gone (exit code @p code): bump the epoch FIRST, then fail
 * everything that waited on it, tear the incarnation down and tell the core.
 * Supervisor thread, no lock held.
 */
static void
on_host_gone(struct proxy *p, int32_t code, bool orderly, bool had_demand)
{
	struct px_output *outs = (struct px_output *)calloc(PX_MAX_OUTPUTS, sizeof(*outs));
	struct px_sync *syncs = (struct px_sync *)calloc(PX_MAX_SYNCS, sizeof(*syncs));

	os_mutex_lock(&p->m);
	// Was anything using this incarnation (an open stream, a call, a warmed
	// model)? After a close-for-update that work is owed a respawn once the
	// maintenance mutex is free (roadmap §3.6): the core's streams only
	// submit again after the RESTORED re-warm, so they cannot be the demand.
	bool had_work = p->open_streams > 0 || p->queued > 0 || p->in_flight;
	for (uint32_t i = 0; i < p->cap_count && !had_work; i++) {
		had_work = p->states[i].state == XRT_CONV_STATE_READY || p->states[i].state == XRT_CONV_STATE_WARMING;
	}
	p->epoch++;
	const bool was_running = p->running;
	p->running = false;
	p->hello_ok = false;
	p->chan_broken = false;
	p->breach = false;
	p->idle_restart = false; // the next host probes afresh
	for (uint32_t i = 0; i < PX_MAX_PENDING; i++) {
		if (p->pending[i].used && !p->pending[i].done) {
			p->pending[i].done = true;
			p->pending[i].result = (int32_t)XRT_ERROR_IPC_FAILURE;
			p->pending[i].reply_bytes = 0;
		}
	}
	p->reader_stop = true;
	if (outs != NULL && syncs != NULL) {
		clear_tables_locked(p, outs, syncs);
	} else {
		memset(p->images, 0, sizeof(p->images));
		memset(p->streams, 0, sizeof(p->streams));
		p->open_streams = 0;
	}
	// Queued commands never reached the host: they are casualties too.
	struct conv_host_cmd *q = p->head;
	p->head = p->tail = NULL;
	p->queued = 0;
	const bool requested = p->stop;
	os_cond_broadcast(&p->cond);
	os_mutex_unlock(&p->m);

	if (p->reader_started) {
		os_thread_join(&p->reader);
		os_thread_destroy(&p->reader);
		p->reader_started = false;
	}
	os_mutex_lock(&p->m);
	struct os_channel *ch = p->ch;
	struct os_process *proc = p->proc;
	p->ch = NULL;
	p->proc = NULL;
	p->host_pid = 0;
	p->reader_stop = false;
	os_mutex_unlock(&p->m);
	os_mutex_lock(&p->send_mtx); // no sender may still hold the channel
	os_mutex_unlock(&p->send_mtx);
	os_channel_destroy(&ch);
	os_process_destroy(&proc);

	// The worker may still be inside a convert on the lane: it leaves on the
	// epoch change before it touches the lane again; wait for that.
	os_mutex_lock(&p->m);
	while (p->in_flight && p->cur_op == CONV_OP_CONVERT) {
		os_cond_wait_timeout_ns(&p->cond, &p->m, (uint64_t)PX_SLICE_MS * 1000000ull);
	}
	os_mutex_unlock(&p->m);
	lane_close(p);
	if (outs != NULL && syncs != NULL) {
		release_outputs(p, outs, PX_MAX_OUTPUTS, syncs, PX_MAX_SYNCS);
	}
	free(outs);
	free(syncs);

	while (q != NULL) {
		struct conv_host_cmd *next = q->next_;
		q->next_ = NULL;
		q->result = XRT_ERROR_IPC_FAILURE;
		q->end_ns = now_ns();
		q->on_complete(q);
		q = next;
	}

	if (!requested) {
		U_LOG_W("[conv:%s] host exited (code %d)%s", p->provider_id, (int)code,
		        was_running ? "" : " before it was up");
		os_mutex_lock(&p->m);
		p->ever_lost = true;
		// The core keeps the provider's tasks WARMING(restarting) and re-warms on
		// RESTORED: the respawn is owed even with nothing queued right now.
		if (code == CONV_HOST_EXIT_UPDATE && !p->luid_restart) {
			U_LOG_W("[conv:%s] host closed for update: tasks WARMING(updating); respawn %s once the "
			        "maintenance mutex is free or the registration changes, never on a timer",
			        p->provider_id, had_work ? "owed" : "on the next demand");
		}
		// Respawned after a crash, an adapter change, an orderly exit that
		// raced work on its way (the casualties are re-warmed on RESTORED), or
		// a close for update of a host that had work (once the maintenance
		// mutex is free, roadmap §3.6).
		p->restart_owed =
		    !orderly || p->luid_restart || had_demand || (code == CONV_HOST_EXIT_UPDATE && had_work);
		p->luid_restart = false;
		p->luid_kill_sent = false;
		os_mutex_unlock(&p->m);
		// An exit 0 nobody expected (a provider calling exit(0) mid-work) is a
		// crash for the core too: report it as one.
		conv_host_raise_event(&p->base, CONV_HOST_EV_LOST, code);
	}
}


/*
 *
 * Supervisor thread.
 *
 */

/*!
 * The host process exited with @p code: classify, tear down, tell the
 * supervisor. An exit 0 is the host's own idle exit (orderly: no accounting,
 * no respawn until demand) ONLY when no provider stream was open on it -- a
 * host never idles out with one, and Restart Manager's
 * forced kill reports 0 (#2056); 20 is closed for update; an exit after our
 * SHUTDOWN is orderly; anything else, and any exit of a host we were killing,
 * is a crash. The core gets the verdict, never a raw 0 / 20 that disagrees
 * with it (CONV_HOST_LOST_ABNORMAL).
 */
static bool
demand_locked(const struct proxy *p);
static void
report_terminal(struct proxy *p);

static void
host_exited(struct proxy *p, int32_t code)
{
	os_mutex_lock(&p->m);
	const bool stopping = p->sup.state == CONV_SUP_STOPPING ||
	                      (p->sup.state == CONV_SUP_KILLING && p->sup.kill_reason == CONV_SUP_KILL_LATE_SHUTDOWN);
	const bool killed = p->sup.state == CONV_SUP_KILLING && !stopping;
	const bool had_demand = demand_locked(p);
	// An open provider stream is the proof the host was not idle (it never
	// idles out with one); its warm pins are not mirrored in the state cache.
	const bool bound = p->open_streams > 0;
	// Exit 0 with nothing bound is the host's own orderly (idle) exit, queued
	// demand or not: a command that raced it is a casualty and re-sent to the
	// next host, which the demand spawns at once. No crash accounting.
	const bool idle = code == CONV_HOST_EXIT_ORDERLY && !stopping && !killed && !bound;
	const bool update = code == CONV_HOST_EXIT_UPDATE && !killed;
	const bool orderly = stopping || idle || update;
	const int32_t detail = orderly ? (update ? CONV_HOST_EXIT_UPDATE : CONV_HOST_EXIT_ORDERLY)
	                               : (conv_host_exit_is_crash(code) ? code : CONV_HOST_LOST_ABNORMAL);
	os_mutex_unlock(&p->m);
	if (!orderly && detail != code) {
		U_LOG_W("[conv:%s] host exit code %d with work bound to it%s: a crash (reported to the core as %d)",
		        p->provider_id, (int)code, killed ? " while being killed" : "", (int)detail);
	}
	on_host_gone(p, detail, orderly, had_demand && orderly);
	os_mutex_lock(&p->m);
	if (idle) {
		conv_supervisor_idle_exited(&p->sup, now_ns());
	} else {
		conv_supervisor_exited(&p->sup, now_ns(), code);
	}
	if (p->sup.state == CONV_SUP_FAILED && p->sup.failure_reason != XRT_CONV_FAIL_CRASH_LOOP) {
		// #2798: a terminal refusal (its probe declined, an ABI reject, ...).
		// Remembered so the status rows can say why the provider is not
		// loaded instead of reading like one that was never started.
		p->load_failure = code;
	} else if (!orderly) {
		p->load_failure = 0; // a crash is not a load refusal: the supervisor's state says it
	}
	os_mutex_unlock(&p->m);
	report_terminal(p);
}

/*
 *
 * The host's stdout / stderr file.
 *
 */

#ifdef XRT_OS_WINDOWS
//! UTF-8 -> UTF-16 into @p out; false if it does not fit.
static bool
px_widen(const char *in, wchar_t *out, int out_count)
{
	return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, in, -1, out, out_count) > 0;
}
#endif

//! Open @p path (UTF-8) with stdio @p mode; NULL on failure.
static FILE *
px_fopen(const char *path, const char *mode)
{
#ifdef XRT_OS_WINDOWS
	wchar_t wpath[1024], wmode[8];
	if (!px_widen(path, wpath, 1024) || !px_widen(mode, wmode, 8)) {
		return NULL;
	}
	return _wfopen(wpath, wmode);
#else
	return fopen(path, mode);
#endif
}

//! Move @p from over @p to (replacing it); false if it could not.
static bool
px_replace_file(const char *from, const char *to)
{
#ifdef XRT_OS_WINDOWS
	wchar_t wfrom[1024], wto[1040];
	if (!px_widen(from, wfrom, 1024) || !px_widen(to, wto, 1040)) {
		return false;
	}
	return MoveFileExW(wfrom, wto, MOVEFILE_REPLACE_EXISTING) != 0;
#else
	return rename(from, to) == 0;
#endif
}

/*!
 * Get the host's stdout / stderr file ready for a spawn: past
 * CONV_HOST_PROXY_LOG_MAX_BYTES it moves to `<path>.1` (replacing the previous
 * one), then one start line is appended so a reader can tell the incarnations
 * apart. NULL (the host's output is discarded) when there is no path or the
 * file cannot be written: a log must never be the reason a host does not start.
 * The first time, one WARN names the file. Supervisor thread only.
 */
static const char *
px_prepare_log(struct proxy *p)
{
	if (p->log_path[0] == '\0') {
		return NULL;
	}
	FILE *f = px_fopen(p->log_path, "ab");
	if (f != NULL && fseek(f, 0, SEEK_END) == 0) {
		const long size = ftell(f);
		if (size > 0 && (unsigned long)size > CONV_HOST_PROXY_LOG_MAX_BYTES) {
			char old[sizeof(p->log_path) + 4];
			(void)snprintf(old, sizeof(old), "%s.1", p->log_path);
			fclose(f);
			(void)px_replace_file(p->log_path, old); // kept appending to if it cannot move
			f = px_fopen(p->log_path, "ab");
		}
	}
	if (f == NULL) {
		if (!p->log_announced) {
			p->log_announced = true;
			U_LOG_W("[conv:%s] cannot write %s: the host's stdout / stderr are discarded", p->provider_id,
			        p->log_path);
		}
		return NULL;
	}
	struct timespec ts;
	if (timespec_get(&ts, TIME_UTC) == 0) {
		ts.tv_sec = time(NULL);
	}
	const time_t t = ts.tv_sec;
	struct tm tm;
#ifdef XRT_OS_WINDOWS
	const bool have_tm = localtime_s(&tm, &t) == 0;
#else
	const bool have_tm = localtime_r(&t, &tm) != NULL;
#endif
	char when[32] = "?";
	if (have_tm) {
		(void)strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
	}
	(void)fprintf(f, "=== %s: starting the conversion host for %s (service pid %ld) ===\n", when, p->provider_id,
	              os_process_current_pid());
	fclose(f);
	if (!p->log_announced) {
		p->log_announced = true;
		U_LOG_W("[conv:%s] the host's stdout / stderr go to %s", p->provider_id, p->log_path);
	}
	return p->log_path;
}

/*! Start the host. false: not running; *out_exit_code says how it ended
 *  (CONV_SUP_EXIT_SPAWN_FAILED when it never started, else the exit code of
 *  a host that quit before connecting its channel, e.g. 10 = ABI reject). */
static bool
do_spawn(struct proxy *p, int32_t *out_exit_code)
{
	*out_exit_code = CONV_SUP_EXIT_SPAWN_FAILED;
	char hint[96];
	(void)snprintf(hint, sizeof(hint), CONV_HOST_WIRE_CHANNEL_FMT, p->provider_id,
	               (unsigned long)os_process_current_pid());
	struct os_channel *ch = NULL;
	char token[256];
	uint64_t child_end = OS_NATIVE_HANDLE_INVALID;
	if (os_channel_create_for_child(hint, &ch, token, sizeof(token), &child_end) != 0) {
		U_LOG_W("[conv:%s] could not create the host channel", p->provider_id);
		return false;
	}
	char parent[32], luid[32];
	// A registration rebind (conv_host_proxy_rebind) rewrites the path on
	// another thread: this spawn uses the copy it took under the lock.
	char binary[sizeof(p->provider_binary)];
	(void)snprintf(parent, sizeof(parent), "%ld", os_process_current_pid());
	os_mutex_lock(&p->m);
	p->spawned_luid = p->cfg.adapter_luid;
	(void)snprintf(luid, sizeof(luid), "%llx", (unsigned long long)p->spawned_luid);
	memcpy(binary, p->provider_binary, sizeof(binary));
	os_mutex_unlock(&p->m);
	const char *args[16 + 8];
	uint32_t n = 0;
	args[n++] = CONV_HOST_ARG_PROVIDER;
	args[n++] = p->provider_id;
	args[n++] = CONV_HOST_ARG_BINARY;
	args[n++] = binary;
	args[n++] = CONV_HOST_ARG_CHANNEL;
	args[n++] = token;
	args[n++] = CONV_HOST_ARG_PARENT;
	args[n++] = parent;
	args[n++] = CONV_HOST_ARG_ADAPTER_LUID;
	args[n++] = luid;
	if (p->cfg.trust_enforce == CONV_HOST_TRUST_AUDIT || p->cfg.trust_enforce == CONV_HOST_TRUST_ENFORCE) {
		args[n++] = CONV_HOST_ARG_TRUST_ENFORCE;
		args[n++] = p->cfg.trust_enforce == CONV_HOST_TRUST_ENFORCE ? "1" : "0";
	}
	for (uint32_t i = 0; i < p->cfg.extra_arg_count && n < 24; i++) {
		args[n++] = p->cfg.extra_args[i];
	}
	struct os_process_spawn_info si;
	memset(&si, 0, sizeof(si));
	si.exe_path = p->host_exe;
	si.args = args;
	si.arg_count = n;
	si.kill_on_parent_exit = true;
	si.channel_child_handle = child_end;
	si.log_path = px_prepare_log(p);
	struct os_process *proc = NULL;
	int spawn_r = os_process_spawn(&si, &proc);
	if (spawn_r != 0 && si.log_path != NULL) {
		// Windows refuses the whole spawn when the log cannot be opened: the
		// host still starts, without its output, and the file is not tried again.
		U_LOG_W("[conv:%s] could not start the host with its output in %s: starting it without", p->provider_id,
		        si.log_path);
		p->log_path[0] = '\0';
		si.log_path = NULL;
		spawn_r = os_process_spawn(&si, &proc);
	}
	if (spawn_r != 0) {
		U_LOG_W("[conv:%s] could not start %s", p->provider_id, p->host_exe);
		os_native_handle_close(child_end);
		os_channel_destroy(&ch);
		return false;
	}
	// The connect is part of the host's start: the connect budget (>= 20 s;
	// a start costs seconds, far more on a loaded box), or the hello budget if longer.
	uint64_t accept_ms = p->sup.cfg.hello_timeout_ns / 1000000ull;
	if (accept_ms < p->cfg.connect_timeout_ms) {
		accept_ms = p->cfg.connect_timeout_ms;
	}
	if (os_channel_accept_child(ch, proc, child_end, (uint32_t)accept_ms) != 0) {
		int32_t code = 0;
		// A host that died on its own (out of memory, a crash in its start-up)
		// reports its real code; only one still there is killed (30).
		if (os_process_wait(proc, PX_SPAWN_EXIT_GRACE_MS, &code) == 1) {
			U_LOG_W("[conv:%s] host exited (code %d) before connecting its channel", p->provider_id, (int)code);
		} else {
			U_LOG_W("[conv:%s] host pid %ld never connected its channel", p->provider_id,
			        os_process_pid(proc));
			(void)os_process_terminate(proc, CONV_HOST_EXIT_WATCHDOG);
			(void)os_process_wait(proc, 2000, &code);
		}
		*out_exit_code = code;
		os_process_destroy(&proc);
		os_channel_destroy(&ch);
		return false;
	}
	os_mutex_lock(&p->m);
	p->proc = proc;
	p->ch = ch;
	p->host_pid = os_process_pid(proc);
	p->reader_stop = false;
	// Per-incarnation state starts clean: nothing a previous host (or a call
	// that raced its death) left behind may act on this one.
	p->chan_broken = false;
	p->hello_ok = false;
	p->breach = false;
	os_mutex_unlock(&p->m);
	if (os_thread_init(&p->reader) == 0 && os_thread_start(&p->reader, reader_main, p) == 0) {
		p->reader_started = true;
	}
	return p->reader_started;
}

static bool
demand_locked(const struct proxy *p)
{
	return p->queued > 0 || p->in_flight || p->open_streams > 0 || p->restart_owed ||
	       (!p->described && (p->cfg.spawn_for_describe || p->want_describe));
}

/*!
 * A restart asked for with conv_host_proxy_restart_when_idle: start it if the
 * host is up and nothing uses it (no provider stream, no call running or
 * queued, no model download). A warmed model is not a use: the core re-warms it
 * on RESTORED. From here to the exit the host counts as down, so a command that
 * arrives meanwhile is refused unharmed and waits for the new host, instead of
 * starting on the one about to end. p->m held.
 */
static void
idle_restart_locked(struct proxy *p)
{
	if (!p->idle_restart || !p->running || p->proc == NULL || p->luid_restart || p->stop || p->queued > 0 ||
	    p->in_flight || p->open_streams > 0) {
		return;
	}
	for (uint32_t i = 0; i < p->cap_count; i++) {
		if (p->states[i].state == XRT_CONV_STATE_DOWNLOADING) {
			return;
		}
	}
	p->idle_restart = false;
	p->luid_restart = true; // the supervisor thread ends it as closed for update; the respawn is owed
	p->broken_mark = p->epoch + 1u;
	U_LOG_W("[conv:%s] the host is idle: restarting it so that its provider looks at the model store again",
	        p->provider_id);
}

//! Report a terminal supervisor state once (FAILED / crash loop).
static void
report_terminal(struct proxy *p)
{
	os_mutex_lock(&p->m);
	struct conv_supervisor_status st;
	conv_supervisor_get_status(&p->sup, &st);
	const bool fresh = st.state == CONV_SUP_FAILED && p->sup.failed_at_ns != p->raised_terminal_at;
	if (fresh) {
		p->raised_terminal_at = p->sup.failed_at_ns;
	}
	const uint32_t reason = st.failure_reason;
	os_mutex_unlock(&p->m);
	if (!fresh) {
		return;
	}
	U_LOG_W("[conv:%s] host FAILED (%s); no respawn until a configuration change", p->provider_id,
	        st.detail != NULL ? st.detail : "?");
	if (reason == XRT_CONV_FAIL_CRASH_LOOP) {
		conv_host_raise_event(&p->base, CONV_HOST_EV_CRASH_LOOP, 0);
	} else {
		conv_host_raise_event(&p->base, CONV_HOST_EV_FAILED, (int32_t)reason);
	}
}

//! The maintenance-mutex check (supervisor thread, no lock held).
static bool
maintenance_probe(struct proxy *p)
{
	if (p->cfg.maintenance_held != NULL) {
		return p->cfg.maintenance_held(p->cfg.maintenance_ud, p->provider_id);
	}
#ifdef XRT_OS_WINDOWS
	char name[160];
	conv_host_proxy_maintenance_mutex_name(p->provider_id, name, sizeof(name));
	return os_named_mutex_held(name);
#else
	return false; // no installer mutex on POSIX (roadmap §3.6)
#endif
}

/*!
 * #2793 (discovery spec §3.8.1): the supervisor wants to spawn. Ask the owner
 * whether the provider's registration is still the one this proxy is bound
 * to, so the spawn and the owner's rescan decide on the same row: an
 * uninstaller (or an installer) changes the row under the maintenance mutex,
 * and this thread sees the release before the owner's watch thread has
 * re-read anything. Not current: the spawn is taken back (not an exit, no
 * accounting) and nothing spawns until the owner re-read the row
 * (conv_host_proxy_rebind / conv_host_proxy_set_registration_pending).
 * Supervisor thread, no lock held. One registry read per host start.
 */
static bool
registration_allows_spawn(struct proxy *p)
{
	if (p->cfg.registration_current == NULL) {
		return true;
	}
	char binary[sizeof(p->provider_binary)];
	os_mutex_lock(&p->m);
	memcpy(binary, p->provider_binary, sizeof(binary));
	const uint32_t gen = p->reg_gen;
	os_mutex_unlock(&p->m);
	if (p->cfg.registration_current(p->cfg.registration_ud, p->provider_id, binary)) {
		return true;
	}
	os_mutex_lock(&p->m);
	conv_supervisor_spawn_withheld(&p->sup);
	// An owner write that landed during the question (a rebind, a "row
	// re-read") is newer than the answer: the next pass asks again.
	const bool hold = gen == p->reg_gen;
	if (hold) {
		p->reg_pending = true;
	}
	conv_supervisor_set_maintenance(&p->sup, p->maintenance_held || p->reg_pending);
	os_mutex_unlock(&p->m);
	if (hold) {
		U_LOG_W(
		    "[conv:%s] host spawn withheld: the registration is not the one this host was bound to (%s); "
		    "waiting for it to be re-read",
		    p->provider_id, binary);
	}
	return false;
}

static void *
sup_main(void *ptr)
{
	struct proxy *p = (struct proxy *)ptr;
	for (;;) {
		const uint64_t t = now_ns();
		os_mutex_lock(&p->m);
		if (p->stop && !conv_supervisor_host_alive(&p->sup) && p->proc == NULL) {
			os_mutex_unlock(&p->m);
			break;
		}
		conv_supervisor_set_demand(&p->sup, t, demand_locked(p));
		if (p->breach) {
			p->breach = false;
			conv_supervisor_watchdog_breach(&p->sup, t);
		}
		const bool broken = p->chan_broken;
		p->chan_broken = false;
		struct os_process *broken_proc = broken ? p->proc : NULL;
		if (broken && broken_proc == NULL) {
			conv_supervisor_channel_broken(&p->sup, t);
		}
		idle_restart_locked(p);
		if (p->luid_restart && !p->luid_kill_sent && p->proc != NULL) {
			// Closed for update: no backoff, no crash accounting; respawned on
			// demand (restart_owed) with the new --adapter-luid.
			p->luid_kill_sent = true;
			(void)os_process_terminate(p->proc, CONV_HOST_EXIT_UPDATE);
		}
		const bool hello = p->hello_ok && !p->running;
		const uint32_t hello_caps = p->hello_caps;
		const bool redescribe = p->redescribe && p->running;
		if (redescribe) {
			p->redescribe = false;
		}
		// Probe the maintenance mutex at 1 Hz, and on every pass while the host
		// is down with demand (a spawn may be due): a spawn must never act on a
		// stale answer (an installer takes the mutex just before its Restart
		// Manager session, and the host's exit 20 follows within milliseconds).
		const bool poll_mutex =
		    t >= p->next_maintenance_ns || (p->sup.demand && !conv_supervisor_host_alive(&p->sup));
		os_mutex_unlock(&p->m);

		if (broken_proc != NULL) {
			// A closed channel is how an exiting host looks first (its own idle
			// exit, exit 20): give it a moment to finish and read its REAL code;
			// only a host still there after that is killed (exit 30).
			int32_t code = 0;
			if (os_process_wait(broken_proc, PX_CHANNEL_EXIT_GRACE_MS, &code) == 1) {
				host_exited(p, code);
				continue;
			}
			U_LOG_W("[conv:%s] host pid %ld still alive %u ms after its channel closed: killing it",
			        p->provider_id, os_process_pid(broken_proc), PX_CHANNEL_EXIT_GRACE_MS);
			os_mutex_lock(&p->m);
			conv_supervisor_channel_broken(&p->sup, now_ns());
			os_mutex_unlock(&p->m);
		}

		if (poll_mutex) {
			const bool held = maintenance_probe(p);
			os_mutex_lock(&p->m);
			const bool changed = held != p->maintenance_held;
			p->maintenance_held = held;
			// #2793: a spawn withheld on the registration stays withheld.
			conv_supervisor_set_maintenance(&p->sup, held || p->reg_pending);
			p->next_maintenance_ns = t + PX_MAINTENANCE_POLL_NS;
			os_mutex_unlock(&p->m);
			if (changed) {
				U_LOG_W("[conv:%s] maintenance mutex %s", p->provider_id,
				        held ? "held (an update is running): no host spawn until it is released"
				             : "released");
			}
		}
		if (hello) {
			os_mutex_lock(&p->m);
			p->hello_ok = false;
			os_mutex_unlock(&p->m);
			bring_up(p, hello_caps);
			continue;
		}
		if (redescribe) {
			uint32_t count = 0;
			os_mutex_lock(&p->m);
			count = p->cap_count;
			os_mutex_unlock(&p->m);
			// The status first, as at bring-up: describe_all bumps the
			// generation the core re-describes on, and the core reads both
			// then. A provider whose platform came back (the provider's
			// inference runtime installed, read by a warm) bumps its
			// generation for exactly this; with the
			// bring-up status kept, the registry dropped it as PLATFORM_ABSENT
			// while its capabilities read READY.
			fetch_provider_status(p);
			// The count may have changed: ask for one more than we know.
			(void)describe_all(p, count + 1 > XRT_CONV_MAX_CAPABILITIES ? count : count + 1);
		}

		os_mutex_lock(&p->m);
		uint64_t next = UINT64_MAX;
		const enum conv_supervisor_action a = conv_supervisor_tick(&p->sup, now_ns(), &next);
		const int32_t kill_code = conv_supervisor_kill_code(&p->sup);
		struct os_process *proc = p->proc;
		os_mutex_unlock(&p->m);

		switch (a) {
		case CONV_SUP_ACTION_SPAWN: {
			if (!registration_allows_spawn(p)) {
				continue;
			}
			int32_t code = CONV_SUP_EXIT_SPAWN_FAILED;
			const bool ok = do_spawn(p, &code);
			const bool started = ok || code != CONV_SUP_EXIT_SPAWN_FAILED;
			os_mutex_lock(&p->m);
			conv_supervisor_spawned(&p->sup, now_ns(), started);
			os_mutex_unlock(&p->m);
			if (!ok) {
				if (started) {
					host_exited(p, code);
				} else {
					on_host_gone(p, code, false, false);
					report_terminal(p);
				}
			}
			continue;
		}
		case CONV_SUP_ACTION_SHUTDOWN: {
			struct conv_host_wire_shutdown sd;
			conv_host_wire_init(&sd, sizeof(sd));
			sd.orderly = 1;
			(void)px_send(p, CONV_HOST_MSG_SHUTDOWN, 0, &sd, sizeof(sd), NULL, 0);
			break;
		}
		case CONV_SUP_ACTION_TERMINATE: {
			int32_t gone_code = 0;
			if (proc != NULL && os_process_wait(proc, 0, &gone_code) == 1) {
				break; // already gone on its own: its real code is read below, not a 30
			}
			if (proc != NULL) {
				U_LOG_W("[conv:%s] killing host pid %ld (exit %d)", p->provider_id, os_process_pid(proc),
				        (int)kill_code);
				(void)os_process_terminate(proc, kill_code);
			}
			break;
		}
		default: break;
		}

		// Wait: for the process when there is one, else on the condition.
		uint64_t wait_ns = (uint64_t)PX_SLICE_MS * 1000000ull;
		const uint64_t t2 = now_ns();
		if (next != UINT64_MAX && next > t2 && next - t2 < wait_ns) {
			wait_ns = next - t2;
		}
		if (proc != NULL) {
			int32_t code = 0;
			const int w = os_process_wait(proc, (uint32_t)(wait_ns / 1000000ull) + 1u, &code);
			if (w == 1) {
				host_exited(p, code);
			}
		} else {
			os_mutex_lock(&p->m);
			if (!p->stop && !p->hello_ok && !p->breach && !p->chan_broken) {
				os_cond_wait_timeout_ns(&p->cond, &p->m, wait_ns);
			}
			os_mutex_unlock(&p->m);
		}
	}
	return NULL;
}


/*
 *
 * Command worker.
 *
 */

/*! Wait until the host is RUNNING (true) or the command cannot be served
 *  (false: proxy stopping, or the supervisor gave up). p->m held. */
/*!
 * The host is down and no command may wait for it (workspace-stability rule:
 * no unbounded waits): a respawn after a crash (backoff, then its start), a
 * close for update, a held maintenance mutex, a kill, a terminal failure. Only
 * the very first lazy start of an idle host is waited for (bounded by the
 * accept and hello timeouts) -- the queued command is that spawn's demand.
 */
static bool
host_down_locked(const struct proxy *p)
{
	if (p->broken_mark == p->epoch + 1u) {
		return true; // its channel broke: it is exiting or about to be killed
	}
	if (p->running) {
		return false;
	}
	switch (p->sup.state) {
	case CONV_SUP_BACKOFF:
	case CONV_SUP_UPDATING:
	case CONV_SUP_KILLING:
	case CONV_SUP_STOPPING:
	case CONV_SUP_FAILED:
	case CONV_SUP_STOPPED: return true;
	case CONV_SUP_IDLE: return p->sup.maintenance_held || p->restart_owed;
	case CONV_SUP_STARTING: return p->restart_owed;
	default: return false;
	}
}

//! A refused command still says "someone wants this host": the respawn is owed.
static void
note_refused_demand_locked(struct proxy *p)
{
	if (p->sup.state != CONV_SUP_FAILED && p->sup.state != CONV_SUP_STOPPED && !p->stop) {
		p->restart_owed = true;
		os_cond_broadcast(&p->cond);
	}
}

static bool
wait_running_locked(struct proxy *p)
{
	for (;;) {
		if (p->stop) {
			return false;
		}
		if (p->running) {
			return true;
		}
		if (host_down_locked(p)) {
			note_refused_demand_locked(p);
			return false; // never wait for a host that is down (completes CONV_CMD_HOST_DOWN)
		}
		os_cond_wait_timeout_ns(&p->cond, &p->m, (uint64_t)PX_SLICE_MS * 1000000ull);
	}
}

static struct px_stream *
stream_find_locked(struct proxy *p, uint64_t id)
{
	for (uint32_t i = 0; i < PX_MAX_STREAMS; i++) {
		if (p->streams[i].used && p->streams[i].id == id) {
			return &p->streams[i];
		}
	}
	return NULL;
}

static bool
cmd_is_cancelled(void *ctx)
{
	const struct conv_host_cmd *c = (const struct conv_host_cmd *)ctx;
	return c->is_cancelled != NULL && c->is_cancelled(c->cancel_ctx);
}

static xrt_result_t
exec_cap_request(struct proxy *p, uint32_t type, struct conv_host_cmd *c)
{
	struct conv_host_wire_cap_request req;
	conv_host_wire_init(&req, sizeof(req));
	req.cap_id = c->cap_id;
	struct conv_host_wire_status st;
	const bool warm = type == CONV_HOST_MSG_WARM;
	xrt_result_t r = px_request(p, type, &req, sizeof(req), NULL, 0, &st, sizeof(st), 0,
	                            warm && c->is_cancelled != NULL ? cmd_is_cancelled : NULL, c, NULL, 0, NULL);
	// Refresh the cached state: the core reads it right after the warm.
	struct conv_host_wire_state_reply sr;
	if (r != XRT_ERROR_IPC_FAILURE &&
	    px_request(p, CONV_HOST_MSG_GET_STATE, &req, sizeof(req), NULL, 0, &sr, sizeof(sr), PX_REQUEST_TIMEOUT_MS,
	               NULL, NULL, NULL, 0, NULL) == XRT_SUCCESS) {
		os_mutex_lock(&p->m);
		for (uint32_t i = 0; i < p->cap_count; i++) {
			if (p->caps[i].cap_id == c->cap_id) {
				conv_host_wire_unpack_state(&sr.state, &p->states[i]);
			}
		}
		os_mutex_unlock(&p->m);
	}
	return r;
}

static xrt_result_t
exec_stream_create(struct proxy *p, struct conv_host_cmd *c)
{
	const struct xrt_conv_stream_info *si = c->stream_info;
	if (si == NULL) {
		return XRT_ERROR_IPC_FAILURE;
	}
	os_mutex_lock(&p->m);
	const uint64_t id = ++p->next_stream_id;
	struct px_stream *s = NULL;
	for (uint32_t i = 0; i < PX_MAX_STREAMS && s == NULL; i++) {
		if (!p->streams[i].used) {
			s = &p->streams[i];
		}
	}
	if (s == NULL) {
		os_mutex_unlock(&p->m);
		return XRT_ERROR_ALLOCATION;
	}
	memset(s, 0, sizeof(*s));
	s->used = true;
	s->id = id;
	s->cap_id = c->cap_id;
	os_mutex_unlock(&p->m);

	struct conv_host_wire_stream_open so;
	conv_host_wire_init(&so, sizeof(so));
	so.cap_id = c->cap_id;
	so.stream = id;
	so.input_kind = si->input_kind;
	so.outputs = si->outputs;
	so.content_hint = si->content_hint;
	so.view_count = si->view_count;
	so.views_layout = si->views_layout;
	so.max_input_width = si->max_input_width;
	so.max_input_height = si->max_input_height;
	struct conv_host_wire_status st;
	const xrt_result_t r = px_request(p, CONV_HOST_MSG_STREAM_OPEN, &so, sizeof(so), NULL, 0, &st, sizeof(st),
	                                  PX_REQUEST_TIMEOUT_MS, NULL, NULL, NULL, 0, NULL);
	os_mutex_lock(&p->m);
	s = stream_find_locked(p, id);
	if (r == XRT_SUCCESS && s != NULL) {
		c->stream = id;
		p->open_streams++;
	} else if (s != NULL) {
		s->used = false;
	}
	os_mutex_unlock(&p->m);
	return r;
}

static xrt_result_t
exec_stream_destroy(struct proxy *p, struct conv_host_cmd *c)
{
	struct conv_host_wire_stream_ref sr;
	conv_host_wire_init(&sr, sizeof(sr));
	sr.stream = c->stream;
	struct conv_host_wire_status st;
	const xrt_result_t r = px_request(p, CONV_HOST_MSG_STREAM_CLOSE, &sr, sizeof(sr), NULL, 0, &st, sizeof(st),
	                                  PX_REQUEST_TIMEOUT_MS, NULL, NULL, NULL, 0, NULL);
	struct px_output dead[PX_MAX_OUTPUTS];
	uint32_t nd = 0;
	os_mutex_lock(&p->m);
	struct px_stream *s = stream_find_locked(p, c->stream);
	if (s != NULL) {
		s->used = false;
		if (p->open_streams > 0) {
			p->open_streams--;
		}
	}
	for (uint32_t i = 0; i < PX_MAX_OUTPUTS; i++) {
		if (p->outputs[i].used && p->outputs[i].stream == c->stream) {
			dead[nd++] = p->outputs[i];
			p->outputs[i].used = false;
		}
	}
	os_mutex_unlock(&p->m);
	release_outputs(p, dead, nd, NULL, 0);
	return r;
}

//! The image slot of @p img (by import_key), or -1.
static int32_t
image_slot_locked(struct proxy *p, const struct xrt_conv_image *img)
{
	for (uint32_t i = 0; i < PX_MAX_IMAGES; i++) {
		if (p->images[i].used && p->images[i].img.import_key == img->import_key &&
		    p->images[i].img.memory_kind == img->memory_kind) {
			return (int32_t)i;
		}
	}
	return -1;
}

//! First-fit scratch range (worker; p->m held).
static bool
scratch_alloc_locked(struct proxy *p, uint64_t len, uint64_t *out_off)
{
	len = (len + 255u) & ~255ull;
	uint64_t at = 0;
	for (;;) {
		bool moved = false;
		for (uint32_t i = 0; i < PX_MAX_IMAGES; i++) {
			const struct px_image *im = &p->images[i];
			if (!im->used || im->scratch_len == 0) {
				continue;
			}
			if (at < im->scratch_off + im->scratch_len && im->scratch_off < at + len) {
				at = (im->scratch_off + im->scratch_len + 255u) & ~255ull;
				moved = true;
			}
		}
		if (!moved) {
			break;
		}
	}
	if (at + len > p->scratch_bytes) {
		return false;
	}
	*out_off = at;
	return true;
}

/*! Make slot @p si known to this incarnation; CPU: refresh its scratch copy
 *  from @p img (the caller's pointer). */
static bool
push_slot(struct proxy *p, int32_t si, const struct xrt_conv_image *img, uint32_t role)
{
	os_mutex_lock(&p->m);
	struct px_image *im = &p->images[si];
	const bool cpu = img->memory_kind == XRT_CONV_MEM_CPU;
	bool need_push = !im->pushed;
	if (cpu && need_push && im->scratch_len == 0) {
		uint64_t off = 0;
		if (img->byte_size == 0 || !scratch_alloc_locked(p, img->byte_size, &off)) {
			os_mutex_unlock(&p->m);
			U_LOG_W("[conv:%s] input image does not fit the lane scratch (%llu bytes)", p->provider_id,
			        (unsigned long long)img->byte_size);
			return false;
		}
		im->scratch_off = off;
		im->scratch_len = img->byte_size;
	}
	const uint64_t scratch_off = im->scratch_off;
	const struct xrt_conv_image svc = im->img;
	os_mutex_unlock(&p->m);

	if (cpu) {
		if (svc.cpu_ptr == NULL || p->lane.ptr == NULL) {
			return false;
		}
		memcpy(p->lane.ptr + p->scratch_base + scratch_off, img->cpu_ptr != NULL ? img->cpu_ptr : svc.cpu_ptr,
		       (size_t)svc.byte_size);
	}
	if (!need_push) {
		return true;
	}
	if (!cpu && !p->have_gpu) {
		return false;
	}
	struct conv_host_wire_register_image ri;
	conv_host_wire_init(&ri, sizeof(ri));
	ri.index = (uint32_t)si;
	// macOS lane: the image travels as its ID, no descriptor (conv_host_wire.h).
	const bool by_id = !cpu && conv_host_wire_image_by_id(svc.memory_kind);
	uint64_t wire_id = 0;
	if (by_id) {
		wire_id = p->gpu.input_wire_id != NULL ? p->gpu.input_wire_id(p->gpu.ud, &svc) : 0;
		if (wire_id == 0) {
			U_LOG_W("[conv:%s] input image kind 0x%x has no ID to send", p->provider_id, svc.memory_kind);
			return false;
		}
	}
	xrt_conv_wire_pack_image(&svc, role, cpu ? p->scratch_base + scratch_off : wire_id, &ri.image);
	uint64_t hs[2];
	uint32_t nh = 0;
	if (!cpu && !by_id) {
		hs[nh++] = svc.handle;
		if (svc.sync.kind != XRT_CONV_SYNC_NONE && svc.sync.kind != XRT_CONV_SYNC_KEYED_MUTEX) {
			hs[nh++] = svc.sync.handle;
		}
	}
	struct conv_host_wire_status st;
	const xrt_result_t r = px_request(p, CONV_HOST_MSG_REGISTER_IMAGE, &ri, sizeof(ri), hs, nh, &st, sizeof(st),
	                                  PX_REQUEST_TIMEOUT_MS, NULL, NULL, NULL, 0, NULL);
	if (r != XRT_SUCCESS) {
		return false;
	}
	os_mutex_lock(&p->m);
	if (p->images[si].used && p->images[si].img.import_key == svc.import_key) {
		p->images[si].pushed = true;
	}
	os_mutex_unlock(&p->m);
	return true;
}

//! A registered input (found by import_key) pushed to this incarnation.
static bool
push_input(struct proxy *p, const struct xrt_conv_image *img, uint32_t role, uint32_t *out_slot)
{
	os_mutex_lock(&p->m);
	const int32_t si = image_slot_locked(p, img);
	os_mutex_unlock(&p->m);
	if (si < 0) {
		return false;
	}
	*out_slot = (uint32_t)si;
	return push_slot(p, si, img, role);
}

//! Drop slot @p si here and on the host (job inputs; worker).
static void
drop_slot(struct proxy *p, int32_t si)
{
	os_mutex_lock(&p->m);
	const bool pushed = p->images[si].pushed;
	memset(&p->images[si], 0, sizeof(p->images[si]));
	const bool running = p->running;
	os_mutex_unlock(&p->m);
	if (pushed && running) {
		struct conv_host_wire_index ui;
		conv_host_wire_init(&ui, sizeof(ui));
		ui.index = (uint32_t)si;
		struct conv_host_wire_status st;
		(void)px_request(p, CONV_HOST_MSG_UNREGISTER_IMAGE, &ui, sizeof(ui), NULL, 0, &st, sizeof(st),
		                 PX_REQUEST_TIMEOUT_MS, NULL, NULL, NULL, 0, NULL);
	}
}

static bool
job_is_cancelled(void *ctx)
{
	const struct xrt_conv_job_control *ctl = (const struct xrt_conv_job_control *)ctx;
	return ctl != NULL && ctl->is_cancelled != NULL && ctl->is_cancelled(ctl->ctx);
}

/*!
 * A job through the satellite: the inputs are registered for the job's
 * lifetime (CPU bytes in the lane scratch: the lowest-numbered open lane, the
 * only one here), JOB_SUBMIT runs to its job_done reply (JOB_CANCEL when the
 * caller's is_cancelled turns true; JOB_PROGRESS is routed to its progress),
 * and the blob comes back as a host shm section that is pulled, mapped and
 * written into the matching sink, then released on the host.
 */
static xrt_result_t
exec_job(struct proxy *p, struct conv_host_cmd *c)
{
	const struct xrt_conv_job_in *in = c->job_in;
	const struct xrt_conv_job_control *ctl = c->job_ctl;
	if (in == NULL || in->image_count > XRT_CONV_MAX_FRAME_IMAGES) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct conv_host_wire_job_submit js;
	conv_host_wire_init(&js, sizeof(js));
	int32_t slots[XRT_CONV_MAX_FRAME_IMAGES];
	uint32_t nslots = 0;
	xrt_result_t r = XRT_SUCCESS;
	for (uint32_t i = 0; i < in->image_count && r == XRT_SUCCESS; i++) {
		os_mutex_lock(&p->m);
		int32_t si = -1;
		for (uint32_t k = 0; k < PX_MAX_IMAGES && si < 0; k++) {
			if (!p->images[k].used) {
				si = (int32_t)k;
				memset(&p->images[k], 0, sizeof(p->images[k]));
				p->images[k].used = true;
				p->images[k].img = in->images[i];
			}
		}
		os_mutex_unlock(&p->m);
		if (si < 0) {
			r = XRT_ERROR_ALLOCATION;
			break;
		}
		slots[nslots++] = si;
		if (!push_slot(p, si, &in->images[i], in->image_role[i])) {
			r = XRT_ERROR_IPC_FAILURE;
			break;
		}
		js.image_idx[i] = (uint32_t)si;
		js.image_role[i] = in->image_role[i];
	}
	for (uint32_t i = in->image_count; i < XRT_CONV_MAX_FRAME_IMAGES; i++) {
		js.image_idx[i] = CONV_HOST_WIRE_NO_INDEX;
	}
	uint64_t job_id = 0;
	uint64_t blob = OS_NATIVE_HANDLE_INVALID;
	struct conv_host_wire_job_done jd;
	memset(&jd, 0, sizeof(jd));
	if (r == XRT_SUCCESS) {
		os_mutex_lock(&p->m);
		job_id = ++p->next_job_id;
		p->cur_job_id = job_id;
		p->cur_job_ctl = ctl;
		os_mutex_unlock(&p->m);
		js.job_id = job_id;
		js.cap_id = c->cap_id;
		js.input_kind = in->input_kind;
		js.image_count = in->image_count;
		js.requested_blob_format = in->requested_blob_format;
		js.job_flags = XRT_CONV_COVERS(in, struct xrt_conv_job_in, job_flags) ? in->job_flags : 0u;
		js.max_input_long_side =
		    XRT_CONV_COVERS(in, struct xrt_conv_job_in, max_input_long_side) ? in->max_input_long_side : 0u;
		if (c->params != NULL) {
			xrt_conv_wire_pack_params(c->params, &js.params);
		}
		r = px_request(p, CONV_HOST_MSG_JOB_SUBMIT, &js, sizeof(js), NULL, 0, &jd, sizeof(jd), 0,
		               ctl != NULL && ctl->is_cancelled != NULL ? job_is_cancelled : NULL, (void *)ctl, NULL,
		               job_id, &blob);
		os_mutex_lock(&p->m);
		p->cur_job_id = 0;
		p->cur_job_ctl = NULL;
		os_mutex_unlock(&p->m);
	}
	// The blob, into the sink that takes it.
	if (r == XRT_SUCCESS && jd.blob_bytes > 0) {
		struct px_shm m;
		if (blob == OS_NATIVE_HANDLE_INVALID || !px_shm_map(&m, blob, jd.blob_bytes)) {
			r = XRT_ERROR_IPC_FAILURE;
		} else {
			blob = OS_NATIVE_HANDLE_INVALID; // owned by m now
			bool delivered = false;
			for (uint32_t i = 0; ctl != NULL && i < ctl->sink_count && !delivered; i++) {
				struct xrt_conv_blob_sink *sk = &ctl->sinks[i];
				if (ctl->sink_count > 1 && (sk->role & jd.written) == 0) {
					continue;
				}
				delivered = true;
				if (sk->begin != NULL && !sk->begin(sk->ctx, jd.blob_format, jd.blob_bytes)) {
					r = XRT_ERROR_IPC_FAILURE;
				} else if (sk->write != NULL && !sk->write(sk->ctx, m.ptr, jd.blob_bytes)) {
					r = XRT_ERROR_IPC_FAILURE;
				}
			}
			px_shm_close(&m);
		}
	}
	if (blob != OS_NATIVE_HANDLE_INVALID) {
		os_native_handle_close(blob);
	}
	if (job_id != 0 && jd.blob_bytes > 0) {
		// The service holds its own copy now: the host closes its section.
		struct conv_host_wire_job_release jr;
		conv_host_wire_init(&jr, sizeof(jr));
		jr.job_id = job_id;
		(void)px_send(p, CONV_HOST_MSG_JOB_RELEASE, 0, &jr, sizeof(jr), NULL, 0);
	}
	// ADR-057: the facts (or the refusal) come back for a failed job too.
	if (c->job_out != NULL && XRT_CONV_COVERS(c->job_out, struct xrt_conv_job_out, splat_result) &&
	    c->job_out->splat_result != NULL) {
		(void)conv_host_wire_unpack_splat_result(&jd.splat_result, c->job_out->splat_result);
	}
	if (r == XRT_SUCCESS && c->job_out != NULL) {
		c->job_out->written = jd.written;
		xrt_conv_wire_unpack_splat_info(&jd.splat_info, &c->job_out->splat_info);
		xrt_conv_wire_unpack_depth_info(&jd.depth_info, &c->job_out->depth_info);
		xrt_conv_wire_unpack_views_info(&jd.views_info, &c->job_out->views_info);
	}
	for (uint32_t i = 0; i < nslots; i++) {
		drop_slot(p, slots[i]);
	}
	return r;
}

//! A current output set for (stream, w, h): ALLOC_OUTPUTS when the extent changed.
static bool
ensure_outputs(struct proxy *p, uint64_t stream, uint32_t w, uint32_t h, bool cpu)
{
	os_mutex_lock(&p->m);
	struct px_stream *s = stream_find_locked(p, stream);
	const bool ok = s != NULL && s->out_w == w && s->out_h == h && s->out_cpu == cpu && s->out_request_id != 0;
	os_mutex_unlock(&p->m);
	if (ok) {
		return true;
	}
	struct conv_host_wire_alloc_outputs ao;
	conv_host_wire_init(&ao, sizeof(ao));
	ao.stream = stream;
	ao.width = w;
	ao.height = h;
	ao.set_count = 1;
	ao.flags = cpu ? CONV_HOST_ALLOC_OUTPUTS_CPU : 0u;
	struct conv_host_wire_status st;
	uint32_t rid = 0;
	const xrt_result_t r = px_request(p, CONV_HOST_MSG_ALLOC_OUTPUTS, &ao, sizeof(ao), NULL, 0, &st, sizeof(st),
	                                  PX_REQUEST_TIMEOUT_MS, NULL, NULL, &rid, 0, NULL);
	if (r != XRT_SUCCESS) {
		return false;
	}
	// The host released the previous set after its reply: drop ours.
	struct px_output dead[PX_MAX_OUTPUTS];
	uint32_t nd = 0;
	os_mutex_lock(&p->m);
	s = stream_find_locked(p, stream);
	if (s != NULL) {
		s->out_w = w;
		s->out_h = h;
		s->out_cpu = cpu;
		s->out_request_id = rid;
	}
	for (uint32_t i = 0; i < PX_MAX_OUTPUTS; i++) {
		struct px_output *o = &p->outputs[i];
		if (o->used && o->stream == stream && o->request_id != rid) {
			dead[nd++] = *o;
			o->used = false;
		}
	}
	os_mutex_unlock(&p->m);
	release_outputs(p, dead, nd, NULL, 0);
	return s != NULL;
}

//! Copy one CPU host output into the runtime target (worker).
static bool
copy_cpu_output(const struct px_output *o, const struct xrt_conv_image *dst)
{
	if (dst->memory_kind != XRT_CONV_MEM_CPU || dst->cpu_ptr == NULL || o->shm.ptr == NULL) {
		return false;
	}
	const uint8_t *src = o->shm.ptr + o->shm_offset;
	uint8_t *d = (uint8_t *)dst->cpu_ptr;
	const uint32_t sstride = o->img.row_stride;
	const uint32_t dstride = dst->row_stride;
	if (sstride == 0 || dstride == 0 || sstride == dstride) {
		const uint64_t n = o->img.byte_size < dst->byte_size ? o->img.byte_size : dst->byte_size;
		memcpy(d, src, (size_t)n);
		return true;
	}
	const uint64_t srows = sstride != 0 ? o->img.byte_size / sstride : 0;
	const uint64_t drows = dst->byte_size / dstride;
	const uint64_t rows = srows < drows ? srows : drows;
	const uint32_t row = sstride < dstride ? sstride : dstride;
	for (uint64_t y = 0; y < rows; y++) {
		memcpy(d + y * dstride, src + y * sstride, row);
	}
	return true;
}

static struct px_output *
output_find_locked(struct proxy *p, uint64_t stream, uint32_t index)
{
	for (uint32_t i = 0; i < PX_MAX_OUTPUTS; i++) {
		if (p->outputs[i].used && p->outputs[i].stream == stream && p->outputs[i].index == index) {
			return &p->outputs[i];
		}
	}
	return NULL;
}

/*! Bring a completion's outputs into the runtime's targets. CPU: memcpy.
 *  GPU: observe the fence on the CPU FIRST (the fence rule), then copy. */
static bool
consume_outputs(struct proxy *p, uint64_t stream, const struct conv_host_wire_complete_record *rec, struct xrt_conv_frame_out *fo)
{
	const struct xrt_conv_image *dst[CONV_HOST_WIRE_OUT_COUNT] = {&fo->views, &fo->depth, &fo->confidence,
	                                                              &fo->disparity};
	bool fence_ok = true;
	if (rec->out_sync_idx != CONV_HOST_WIRE_NO_INDEX) {
		fence_ok = false;
		void *fence = NULL;
		uint64_t to_open = OS_NATIVE_HANDLE_INVALID;
		os_mutex_lock(&p->m);
		for (uint32_t i = 0; i < PX_MAX_SYNCS; i++) {
			struct px_sync *s = &p->syncs[i];
			if (s->used && s->index == rec->out_sync_idx) {
				if (s->fence == NULL && s->handle != OS_NATIVE_HANDLE_INVALID) {
					to_open = s->handle;
					s->handle = OS_NATIVE_HANDLE_INVALID;
				}
				fence = s->fence;
				break;
			}
		}
		os_mutex_unlock(&p->m);
		if (fence == NULL && to_open != OS_NATIVE_HANDLE_INVALID && p->have_gpu &&
		    p->gpu.open_fence(p->gpu.ud, to_open, &fence)) {
			os_mutex_lock(&p->m);
			for (uint32_t i = 0; i < PX_MAX_SYNCS; i++) {
				if (p->syncs[i].used && p->syncs[i].index == rec->out_sync_idx) {
					p->syncs[i].fence = fence;
				}
			}
			os_mutex_unlock(&p->m);
		}
		if (fence != NULL && p->have_gpu) {
			fence_ok = p->gpu.observe_fence(p->gpu.ud, fence, rec->out_fence_value, PX_FENCE_TIMEOUT_MS);
		}
		if (!fence_ok) {
			U_LOG_W("[conv:%s] output fence %u never reached %llu: result dropped", p->provider_id,
			        rec->out_sync_idx, (unsigned long long)rec->out_fence_value);
			return false;
		}
	}
	for (uint32_t role = 0; role < CONV_HOST_WIRE_OUT_COUNT; role++) {
		const uint32_t idx = rec->out_image_idx[role];
		if (idx == CONV_HOST_WIRE_NO_INDEX || dst[role]->memory_kind == 0) {
			continue;
		}
		os_mutex_lock(&p->m);
		struct px_output *o = output_find_locked(p, stream, idx);
		struct px_output copy;
		const bool found = o != NULL;
		if (found) {
			if (o->img.memory_kind != XRT_CONV_MEM_CPU && o->gpu_ctx == NULL &&
			    o->gpu_handle != OS_NATIVE_HANDLE_INVALID && p->have_gpu) {
				// Opened lazily, on the worker (the gpu ops' thread).
				uint64_t hdl = o->gpu_handle;
				o->gpu_handle = OS_NATIVE_HANDLE_INVALID;
				struct xrt_conv_image desc = o->img;
				os_mutex_unlock(&p->m);
				void *ctx = NULL;
				const bool opened = p->gpu.open_output(p->gpu.ud, hdl, &desc, &ctx);
				os_mutex_lock(&p->m);
				o = output_find_locked(p, stream, idx);
				if (o != NULL && opened) {
					o->gpu_ctx = ctx;
				} else if (opened) {
					p->gpu.close_output(p->gpu.ud, ctx);
				}
			}
			if (o != NULL) {
				copy = *o;
			}
		}
		os_mutex_unlock(&p->m);
		if (!found || o == NULL) {
			return false;
		}
		bool ok;
		if (copy.img.memory_kind == XRT_CONV_MEM_CPU) {
			ok = copy_cpu_output(&copy, dst[role]);
		} else {
			ok = p->have_gpu && copy.gpu_ctx != NULL && p->gpu.copy_output(p->gpu.ud, copy.gpu_ctx, dst[role]);
		}
		if (!ok) {
			return false;
		}
	}
	return true;
}

/*! @name Where a satellite convert failed (one WARN per stage per stream, #2153). @{ */
#define PX_STAGE_INPUT 1u   //!< registering / copying an input into the host
#define PX_STAGE_OUTPUTS 2u //!< allocating the host's output set
#define PX_STAGE_CONVERT 4u //!< the host's convert (the provider, or the host's own input / output lookup)
#define PX_STAGE_COPY 8u    //!< bringing the host's outputs into the service's targets
/*! @} */

/*!
 * One WARN naming the failing stage of a satellite convert, the first time
 * that stage fails for @p stream: a stream failing every frame logs once
 * (the core counts the failures), a new stage logs again.
 */
static void
warn_stage(struct proxy *p, uint64_t stream, uint32_t stage, xrt_result_t r)
{
	os_mutex_lock(&p->m);
	struct px_stream *s = stream_find_locked(p, stream);
	const bool first = s != NULL && (s->warned_stages & stage) == 0;
	if (first) {
		s->warned_stages |= stage;
	}
	os_mutex_unlock(&p->m);
	if (!first) {
		return;
	}
	const char *what = stage == PX_STAGE_INPUT     ? "input registration / copy into the host"
	                   : stage == PX_STAGE_OUTPUTS ? "host output allocation"
	                   : stage == PX_STAGE_CONVERT ? "the host's convert (provider or host lookup)"
	                                               : "copying the host's outputs into the service targets";
	U_LOG_W(
	    "[conv:%s] stream %llu: satellite convert failed at %s (xrt_result %d); further failures at this "
	    "stage are counted, not logged",
	    p->provider_id, (unsigned long long)stream, what, (int)r);
}

//! Every target the core asked for is CPU memory (the host must then give CPU outputs).
static bool
targets_are_cpu(const struct xrt_conv_frame_out *fo)
{
	const struct xrt_conv_image *t[4] = {&fo->views, &fo->depth, &fo->confidence, &fo->disparity};
	bool any = false;
	for (uint32_t i = 0; i < 4; i++) {
		if (t[i]->memory_kind == 0) {
			continue;
		}
		if (t[i]->memory_kind != XRT_CONV_MEM_CPU) {
			return false;
		}
		any = true;
	}
	return any;
}

static xrt_result_t
exec_convert(struct proxy *p, struct conv_host_cmd *c, uint32_t epoch)
{
	const struct xrt_conv_frame_in *fin = c->frame_in;
	struct xrt_conv_frame_out *fo = c->frame_out;
	if (fin == NULL || fo == NULL || fin->image_count == 0 || fin->image_count > XRT_CONV_MAX_FRAME_IMAGES) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct conv_host_wire_submit_record rec;
	memset(&rec, 0, sizeof(rec));
	for (uint32_t i = 0; i < fin->image_count; i++) {
		uint32_t slot = 0;
		if (!push_input(p, &fin->images[i], fin->image_role[i], &slot)) {
			warn_stage(p, c->stream, PX_STAGE_INPUT, XRT_ERROR_IPC_FAILURE);
			return XRT_ERROR_IPC_FAILURE;
		}
		rec.in_image_idx[i] = slot;
		rec.in_image_role[i] = fin->image_role[i];
	}
	for (uint32_t i = fin->image_count; i < XRT_CONV_MAX_FRAME_IMAGES; i++) {
		rec.in_image_idx[i] = CONV_HOST_WIRE_NO_INDEX;
	}
	if (!ensure_outputs(p, c->stream, fin->images[0].width, fin->images[0].height, targets_are_cpu(fo))) {
		warn_stage(p, c->stream, PX_STAGE_OUTPUTS, XRT_ERROR_IPC_FAILURE);
		return XRT_ERROR_IPC_FAILURE;
	}
	os_mutex_lock(&p->m);
	const bool same = p->epoch == epoch && p->running;
	rec.seq = ++p->seq;
	os_mutex_unlock(&p->m);
	if (!same) {
		return XRT_ERROR_IPC_FAILURE;
	}
	rec.stream = c->stream;
	rec.op = CONV_HOST_RING_OP_CONVERT;
	rec.image_count = fin->image_count;
	rec.in_sync_idx = CONV_HOST_WIRE_NO_INDEX; // inputs are complete at hand-over (the core's S0 drained)
	rec.submit_time_ns = now_ns();
	if (c->params != NULL) {
		xrt_conv_wire_pack_params(c->params, &rec.params);
	}
	xrt_conv_wire_pack_depth_info(&fin->depth_in_info, &rec.depth_in_info);

	bool wake = false;
	if (u_shm_ring_push(&p->submit_ring, &rec, &wake) != U_SHM_RING_OK) {
		os_mutex_lock(&p->m);
		p->chan_broken = true;
		p->broken_mark = p->epoch + 1u;
		os_cond_broadcast(&p->cond);
		os_mutex_unlock(&p->m);
		return XRT_ERROR_IPC_FAILURE;
	}
	if (wake) {
		(void)os_wake_signal(&p->wake_to_host);
	}

	// One convert in flight: the next completion is ours (older ones are stale).
	struct conv_host_wire_complete_record done;
	for (;;) {
		const enum u_shm_ring_result rr = u_shm_ring_pop(&p->complete_ring, &done);
		if (rr == U_SHM_RING_OK) {
			if (done.seq == rec.seq) {
				break;
			}
			continue;
		}
		if (rr == U_SHM_RING_CORRUPT) {
			os_mutex_lock(&p->m);
			p->chan_broken = true;
			p->broken_mark = p->epoch + 1u;
			os_cond_broadcast(&p->cond);
			os_mutex_unlock(&p->m);
			return XRT_ERROR_IPC_FAILURE;
		}
		os_mutex_lock(&p->m);
		const bool gone = p->epoch != epoch || p->stop;
		os_mutex_unlock(&p->m);
		if (gone) {
			return XRT_ERROR_IPC_FAILURE;
		}
		if (u_shm_ring_prepare_wait(&p->complete_ring)) {
			(void)os_wake_wait(&p->wake_from_host, PX_SLICE_MS);
			u_shm_ring_finish_wait(&p->complete_ring);
		}
	}
	if ((xrt_result_t)done.status != XRT_SUCCESS) {
		warn_stage(p, c->stream, PX_STAGE_CONVERT, (xrt_result_t)done.status);
		return (xrt_result_t)done.status;
	}
	if (!consume_outputs(p, c->stream, &done, fo)) {
		warn_stage(p, c->stream, PX_STAGE_COPY, XRT_ERROR_IPC_FAILURE);
		return XRT_ERROR_IPC_FAILURE;
	}
	fo->written = done.written;
	xrt_conv_wire_unpack_views_info(&done.views_info, &fo->views_info);
	xrt_conv_wire_unpack_depth_info(&done.depth_info, &fo->depth_info);
	return XRT_SUCCESS;
}

static void *
worker_main(void *ptr)
{
	struct proxy *p = (struct proxy *)ptr;
	os_mutex_lock(&p->m);
	for (;;) {
		while (p->head == NULL && !p->stop) {
			os_cond_wait(&p->cond, &p->m);
		}
		if (p->head == NULL && p->stop) {
			break;
		}
		struct conv_host_cmd *c = p->head;
		// Nothing to undo in a host that is not running: its provider streams
		// and resident models died with it. Never spawn one just to close
		// (core teardown destroys streams after the host may have gone idle).
		if (!p->running && (c->op == CONV_OP_STREAM_DESTROY || c->op == CONV_OP_EVICT)) {
			p->head = c->next_;
			if (p->head == NULL) {
				p->tail = NULL;
			}
			p->queued--;
			os_mutex_unlock(&p->m);
			c->next_ = NULL;
			c->result = XRT_SUCCESS;
			c->end_ns = now_ns();
			c->on_complete(c);
			os_mutex_lock(&p->m);
			continue;
		}
		// Wait for the host (lazy spawn: the queued command is the demand).
		if (!wait_running_locked(p)) {
			if (p->head == c) {
				p->head = c->next_;
				if (p->head == NULL) {
					p->tail = NULL;
				}
				p->queued--;
				os_mutex_unlock(&p->m);
				c->next_ = NULL;
				c->blocked |= CONV_CMD_HOST_DOWN;
				c->result = XRT_ERROR_IPC_FAILURE;
				c->end_ns = now_ns();
				c->on_complete(c);
				os_mutex_lock(&p->m);
			}
			continue;
		}
		if (p->head != c) {
			continue; // a loss failed the queue meanwhile
		}
		p->head = c->next_;
		if (p->head == NULL) {
			p->tail = NULL;
		}
		p->queued--;
		c->next_ = NULL;
		const uint32_t epoch = p->epoch;
		p->in_flight = true;
		p->cur_op = c->op;
		p->cur_cap = c->cap_id;
		p->cur_since_ns = c->start_ns = now_ns();
		os_mutex_unlock(&p->m);

		xrt_result_t r;
		switch (c->op) {
		case CONV_OP_WARM: r = exec_cap_request(p, CONV_HOST_MSG_WARM, c); break;
		case CONV_OP_EVICT: r = exec_cap_request(p, CONV_HOST_MSG_EVICT, c); break;
		case CONV_OP_STREAM_CREATE: r = exec_stream_create(p, c); break;
		case CONV_OP_STREAM_DESTROY: r = exec_stream_destroy(p, c); break;
		case CONV_OP_CONVERT: r = exec_convert(p, c, epoch); break;
		case CONV_OP_JOB: r = exec_job(p, c); break;
		default: r = XRT_ERROR_FEATURE_NOT_SUPPORTED; break;
		}

		os_mutex_lock(&p->m);
		if (r != XRT_SUCCESS && (p->epoch != epoch || p->broken_mark == epoch + 1u)) {
			r = XRT_ERROR_IPC_FAILURE; // the process it ran in is gone (or going)
			c->blocked |= CONV_CMD_HOST_LOST;
		}
		p->in_flight = false;
		p->cur_op = 0;
		p->cur_since_ns = 0;
		p->calls_total++;
		os_cond_broadcast(&p->cond);
		os_mutex_unlock(&p->m);
		c->result = r;
		c->end_ns = now_ns();
		c->on_complete(c);
		os_mutex_lock(&p->m);
	}
	os_mutex_unlock(&p->m);
	return NULL;
}


/*
 *
 * conv_host_ops.
 *
 */

static xrt_result_t
px_describe_cap(struct conv_host *h, uint32_t index, struct xrt_conv_capability *out, uint32_t *out_count)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	if (!p->described) {
		os_mutex_unlock(&p->m);
		return XRT_ERROR_IPC_FAILURE; // not yet: the describe cache answers, the host is on its way
	}
	if (out_count != NULL) {
		*out_count = p->cap_count;
	}
	xrt_result_t r = XRT_SUCCESS;
	if (out != NULL) {
		if (index < p->cap_count) {
			*out = p->caps[index];
		} else {
			r = XRT_ERROR_FEATURE_NOT_SUPPORTED;
		}
	}
	os_mutex_unlock(&p->m);
	return r;
}

static uint64_t
px_get_generation(struct conv_host *h)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	const uint64_t g = p->generation;
	os_mutex_unlock(&p->m);
	return g;
}

static xrt_result_t
px_get_state(struct conv_host *h, uint32_t cap_id, struct xrt_conv_state *out)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	xrt_result_t r = XRT_ERROR_IPC_FAILURE;
	// Only the running incarnation's view counts: a dead or starting host has
	// none (the core keeps its WARMING(restarting) until RESTORED).
	if (p->running) {
		for (uint32_t i = 0; i < p->cap_count; i++) {
			if (p->caps[i].cap_id == cap_id) {
				*out = p->states[i];
				r = XRT_SUCCESS;
			}
		}
	}
	os_mutex_unlock(&p->m);
	return r;
}

static xrt_result_t
px_get_output_desc(struct conv_host *h, uint64_t stream, uint32_t w, uint32_t hgt, struct xrt_conv_output_desc *out)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	struct px_stream *s = stream_find_locked(p, stream);
	if (s != NULL && s->desc_cached && s->desc_w == w && s->desc_h == hgt) {
		*out = s->desc;
		os_mutex_unlock(&p->m);
		return XRT_SUCCESS;
	}
	const bool ok = s != NULL && p->running;
	os_mutex_unlock(&p->m);
	if (!ok) {
		return XRT_ERROR_IPC_FAILURE;
	}
	struct conv_host_wire_output_desc_request rq;
	conv_host_wire_init(&rq, sizeof(rq));
	rq.stream = stream;
	rq.width = w;
	rq.height = hgt;
	struct conv_host_wire_output_desc_reply rp;
	const xrt_result_t r = px_request(p, CONV_HOST_MSG_GET_OUTPUT_DESC, &rq, sizeof(rq), NULL, 0, &rp, sizeof(rp),
	                                  PX_REQUEST_TIMEOUT_MS, NULL, NULL, NULL, 0, NULL);
	if (r != XRT_SUCCESS) {
		return r;
	}
	memset(out, 0, sizeof(*out));
	out->struct_size = (uint32_t)sizeof(*out);
	out->views_width = rp.views_width;
	out->views_height = rp.views_height;
	out->views_format = rp.views_format;
	out->depth_width = rp.depth_width;
	out->depth_height = rp.depth_height;
	out->depth_format = rp.depth_format;
	out->confidence_width = rp.confidence_width;
	out->confidence_height = rp.confidence_height;
	out->confidence_format = rp.confidence_format;
	out->disparity_width = rp.disparity_width;
	out->disparity_height = rp.disparity_height;
	out->disparity_format = rp.disparity_format;
	os_mutex_lock(&p->m);
	s = stream_find_locked(p, stream);
	if (s != NULL) {
		s->desc = *out;
		s->desc_w = w;
		s->desc_h = hgt;
		s->desc_cached = true;
	}
	os_mutex_unlock(&p->m);
	return XRT_SUCCESS;
}

static xrt_result_t
px_submit(struct conv_host *h, struct conv_host_cmd *cmd)
{
	struct proxy *p = px(h);
	if (cmd == NULL || cmd->on_complete == NULL || cmd->op == CONV_OP_NONE || cmd->op > CONV_OP_JOB) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	os_mutex_lock(&p->m);
	cmd->blocked = 0;
	if (p->stop || host_down_locked(p)) {
		// Refused at once, never queued behind a host that is not coming
		// back on its own (#2056): the caller keeps its frame pending.
		note_refused_demand_locked(p);
		cmd->blocked |= CONV_CMD_HOST_DOWN;
		os_mutex_unlock(&p->m);
		return XRT_ERROR_IPC_FAILURE;
	}
	cmd->result = XRT_SUCCESS;
	cmd->queued_ns = now_ns();
	cmd->start_ns = cmd->end_ns = 0;
	cmd->next_ = NULL;
	if (p->tail != NULL) {
		p->tail->next_ = cmd;
	} else {
		p->head = cmd;
	}
	p->tail = cmd;
	p->queued++;
	if (p->in_flight) {
		cmd->blocked |= CONV_CMD_BLOCKED_BY_OTHER;
	}
	os_cond_broadcast(&p->cond);
	os_mutex_unlock(&p->m);
	return XRT_SUCCESS;
}

static void
px_refresh_caps(struct conv_host *h)
{
	(void)h; // the host sizes its own exec threads from the provider's declaration
}

static bool
px_get_provider_status(struct conv_host *h, struct xrt_conv_provider_status *out)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	const bool known = p->status_known;
	if (known) {
		*out = p->provider_status;
	}
	os_mutex_unlock(&p->m);
	return known; // what the host process read from the provider at its last bring-up
}

static xrt_result_t
px_register_image(struct conv_host *h, const struct xrt_conv_image *img, uint32_t *out_index)
{
	struct proxy *p = px(h);
	if (img == NULL || out_index == NULL || img->memory_kind == 0) {
		return XRT_ERROR_ALLOCATION;
	}
	if (img->memory_kind != XRT_CONV_MEM_CPU && !p->have_gpu) {
		return XRT_ERROR_FEATURE_NOT_SUPPORTED;
	}
	os_mutex_lock(&p->m);
	for (uint32_t i = 0; i < PX_MAX_IMAGES; i++) {
		if (!p->images[i].used) {
			memset(&p->images[i], 0, sizeof(p->images[i]));
			p->images[i].used = true;
			p->images[i].img = *img;
			*out_index = ((p->epoch & 0xFFFFu) << PX_IDX_BITS) | i;
			os_mutex_unlock(&p->m);
			return XRT_SUCCESS; // pushed to the host at its first use as an input
		}
	}
	os_mutex_unlock(&p->m);
	return XRT_ERROR_ALLOCATION;
}

static bool
index_live_locked(struct proxy *p, uint32_t index, uint32_t *out_slot)
{
	const uint32_t slot = index & ((1u << PX_IDX_BITS) - 1u);
	if ((index >> PX_IDX_BITS) != (p->epoch & 0xFFFFu) || slot >= PX_MAX_IMAGES || !p->images[slot].used) {
		return false;
	}
	*out_slot = slot;
	return true;
}

static void
px_unregister_image(struct conv_host *h, uint32_t index)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	uint32_t slot = 0;
	if (!index_live_locked(p, index, &slot)) {
		os_mutex_unlock(&p->m);
		return; // a dead incarnation's index: nothing to drop
	}
	const bool pushed = p->images[slot].pushed;
	memset(&p->images[slot], 0, sizeof(p->images[slot]));
	const bool running = p->running;
	os_mutex_unlock(&p->m);
	if (pushed && running) {
		// Fire-and-forget would leave a reply nobody waits for; this is a
		// slot-lifetime event (rare), so a short request is fine.
		struct conv_host_wire_index ui;
		conv_host_wire_init(&ui, sizeof(ui));
		ui.index = slot;
		struct conv_host_wire_status st;
		(void)px_request(p, CONV_HOST_MSG_UNREGISTER_IMAGE, &ui, sizeof(ui), NULL, 0, &st, sizeof(st),
		                 PX_REQUEST_TIMEOUT_MS, NULL, NULL, NULL, 0, NULL);
	}
}

static bool
px_lookup_image(struct conv_host *h, uint32_t index, struct xrt_conv_image *out)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	uint32_t slot = 0;
	const bool ok = index_live_locked(p, index, &slot);
	if (ok) {
		*out = p->images[slot].img;
	}
	os_mutex_unlock(&p->m);
	return ok;
}

static void
px_heartbeat(struct conv_host *h, struct conv_host_heartbeat *out)
{
	struct proxy *p = px(h);
	memset(out, 0, sizeof(*out));
	os_mutex_lock(&p->m);
	out->in_flight = p->in_flight ? 1u : 0u;
	out->queued = p->queued;
	out->oldest_op = p->in_flight ? p->cur_op : 0u;
	out->oldest_cap_id = p->in_flight ? p->cur_cap : 0u;
	out->oldest_since_ns = p->in_flight ? p->cur_since_ns : 0u;
	out->calls_total = p->calls_total;
	out->exec_threads = p->hb_host.exec_threads;
	out->hung = false;
	os_mutex_unlock(&p->m);
}

static void
px_abandon(struct conv_host *h)
{
	// The core's watchdog (roadmap §5.3 limits): kill the host (exit 30). The
	// loss then takes the crash path. Never raises an event from here.
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	p->breach = true;
	os_cond_broadcast(&p->cond);
	os_mutex_unlock(&p->m);
}

static bool
px_is_down(struct conv_host *h)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	const bool down = p->stop || host_down_locked(p);
	os_mutex_unlock(&p->m);
	return down;
}

static uint32_t
px_get_epoch(struct conv_host *h)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	const uint32_t e = p->epoch;
	os_mutex_unlock(&p->m);
	return e;
}

static void
px_begin_shutdown(struct conv_host *h)
{
	// Stop flag + orderly shutdown, no join: the worker's convert wait sees
	// p->stop within one slice and returns IPC_FAILURE; submit refuses; the
	// supervisor sends SHUTDOWN and kills a host that cannot answer after
	// the grace. Idempotent (px_destroy repeats it).
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	p->stop = true;
	conv_supervisor_service_shutdown(&p->sup, now_ns());
	os_cond_broadcast(&p->cond);
	os_mutex_unlock(&p->m);
}

static void
px_destroy(struct conv_host **h_ptr)
{
	struct proxy *p = px(*h_ptr);
	*h_ptr = NULL;
	px_begin_shutdown(&p->base);
	if (p->sup_started) {
		os_thread_join(&p->sup_thread);
		os_thread_destroy(&p->sup_thread);
	}
	if (p->proc != NULL) {
		// The supervisor left with a process still there (should not happen): kill it.
		(void)os_process_terminate(p->proc, CONV_HOST_EXIT_WATCHDOG);
		int32_t code = 0;
		(void)os_process_wait(p->proc, 3000, &code);
		on_host_gone(p, code, true, false);
	}
	if (p->worker_started) {
		os_thread_join(&p->worker);
		os_thread_destroy(&p->worker);
	}
	// Anything still queued (submitted during shutdown): fail it.
	struct conv_host_cmd *q = p->head;
	p->head = p->tail = NULL;
	while (q != NULL) {
		struct conv_host_cmd *next = q->next_;
		q->next_ = NULL;
		q->result = XRT_ERROR_IPC_FAILURE;
		q->on_complete(q);
		q = next;
	}
	lane_close(p);
	if (p->have_gpu && p->gpu.destroy != NULL) {
		p->gpu.destroy(p->gpu.ud);
	}
	os_cond_destroy(&p->cond);
	os_mutex_destroy(&p->send_mtx);
	os_mutex_destroy(&p->m);
	free(p);
}

static uint32_t
px_get_license_state(struct conv_host *h, struct xrt_component_license_state *out)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	*out = p->license;
	os_mutex_unlock(&p->m);
	out->struct_size = (uint32_t)sizeof(*out);
	return out->state; // what the host process last reported; not_applicable before its first message
}

static int32_t
px_get_load_failure(struct conv_host *h)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	const int32_t code = p->load_failure;
	os_mutex_unlock(&p->m);
	return code;
}

static bool
px_activate(
    struct conv_host *h, const char *token, struct xrt_component_license_state *out_state, char *err, uint32_t err_cap)
{
	struct proxy *p = px(h);
	struct xrt_component_license_state local;
	struct xrt_component_license_state *st = out_state != NULL ? out_state : &local;
	xrt_component_license_state_init(st);
	if (err != NULL && err_cap > 0) {
		err[0] = '\0';
	}
	const size_t n = token != NULL ? strlen(token) : 0;
	if (n == 0 || n >= XRT_COMPONENT_ACTIVATION_TOKEN_MAX) {
		if (err != NULL && err_cap > 0) {
			(void)snprintf(err, err_cap, "the token is empty or too long");
		}
		return false;
	}
	// Heap, not stack: the request is 2 KB and this runs on a caller's thread.
	struct conv_host_wire_activate *q = calloc(1, sizeof(*q));
	if (q == NULL) {
		return false;
	}
	conv_host_wire_init(q, sizeof(*q));
	q->token_bytes = (uint32_t)n;
	memcpy(q->token, token, n);
	struct conv_host_wire_activate_reply rep;
	const xrt_result_t r = px_request(p, CONV_HOST_MSG_ACTIVATE, q, sizeof(*q), NULL, 0, &rep, sizeof(rep),
	                                  PX_ACTIVATE_TIMEOUT_MS, NULL, NULL, NULL, 0, NULL);
	memset(q, 0, sizeof(*q)); // the token does not linger in freed memory
	free(q);
	if (r != XRT_SUCCESS) {
		if (err != NULL && err_cap > 0) {
			(void)snprintf(err, err_cap, "%s",
			               r == XRT_ERROR_FEATURE_NOT_SUPPORTED
			                   ? "the provider has no activation slot"
			                   : "the conversion host is not running or did not answer");
		}
		return false;
	}
	st->state = rep.state;
	st->source = rep.source;
	st->activation = rep.activation;
	st->expiry_unix_s = rep.expiry_unix_s;
	conv_host_wire_set_str(st->message, sizeof(st->message), rep.message);
	conv_host_wire_set_str(st->purchase_url, sizeof(st->purchase_url), rep.purchase_url);
	xrt_component_license_state_sanitize(st);
	os_mutex_lock(&p->m);
	p->license = *st;
	os_mutex_unlock(&p->m);
	if (rep.accepted == 0 && err != NULL && err_cap > 0) {
		rep.error[sizeof(rep.error) - 1] = '\0';
		(void)snprintf(err, err_cap, "%s", rep.error);
	}
	return rep.accepted != 0;
}

static const struct conv_host_ops k_proxy_ops = {
    .describe_cap = px_describe_cap,
    .get_generation = px_get_generation,
    .get_provider_status = px_get_provider_status,
    .get_state = px_get_state,
    .get_output_desc = px_get_output_desc,
    .submit = px_submit,
    .refresh_caps = px_refresh_caps,
    .register_image = px_register_image,
    .unregister_image = px_unregister_image,
    .lookup_image = px_lookup_image,
    .heartbeat = px_heartbeat,
    .abandon = px_abandon,
    .begin_shutdown = px_begin_shutdown,
    .get_epoch = px_get_epoch,
    .is_down = px_is_down,
    .destroy = px_destroy,
    .get_license_state = px_get_license_state,
    .activate = px_activate,
    .get_load_failure = px_get_load_failure,
};


/*
 *
 * Create.
 *
 */

void
conv_host_proxy_config_defaults(struct conv_host_proxy_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->spawn_for_describe = false; // the describe cache answers; conv_host_proxy_request_describe when it cannot
	cfg->connect_timeout_ms = CONV_HOST_PROXY_CONNECT_TIMEOUT_MS_DEFAULT;
}

xrt_result_t
conv_host_proxy_create(const struct conv_host_proxy_config *cfg, struct conv_host **out_host)
{
	if (cfg == NULL || out_host == NULL || cfg->provider_id == NULL || cfg->host_exe == NULL ||
	    cfg->provider_binary == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	struct proxy *p = (struct proxy *)calloc(1, sizeof(*p));
	if (p == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	p->base.ops = &k_proxy_ops;
	p->base.hosting = 2u; // CONV_HOSTING_SATELLITE
	p->cfg = *cfg;
	conv_host_wire_set_str(p->base.provider_id, sizeof(p->base.provider_id), cfg->provider_id);
	conv_host_wire_set_str(p->provider_id, sizeof(p->provider_id), cfg->provider_id);
	conv_host_wire_set_str(p->provider_binary, sizeof(p->provider_binary), cfg->provider_binary);
	conv_host_wire_set_str(p->host_exe, sizeof(p->host_exe), cfg->host_exe);
	conv_host_wire_set_str(p->log_path, sizeof(p->log_path), cfg->log_path);
	p->cfg.provider_id = p->provider_id;
	p->cfg.provider_binary = p->provider_binary;
	p->cfg.host_exe = p->host_exe;
	p->cfg.log_path = NULL;
	p->cfg.supervisor = NULL;
	if (cfg->gpu != NULL) {
		p->gpu = *cfg->gpu;
		p->have_gpu = true;
	}
	p->cfg.gpu = NULL;
	p->lane.handle = OS_NATIVE_HANDLE_INVALID;
	if (p->cfg.connect_timeout_ms < CONV_HOST_PROXY_CONNECT_TIMEOUT_MS_DEFAULT) {
		p->cfg.connect_timeout_ms = CONV_HOST_PROXY_CONNECT_TIMEOUT_MS_DEFAULT;
	}
	conv_supervisor_init(&p->sup, cfg->supervisor);
	// The hello deadline covers the same start-up: never shorter than the connect budget.
	const uint64_t connect_ns = (uint64_t)p->cfg.connect_timeout_ms * 1000000ull;
	if (p->sup.cfg.hello_timeout_ns < connect_ns) {
		p->sup.cfg.hello_timeout_ns = connect_ns;
	}
	if (os_mutex_init(&p->m) != 0 || os_mutex_init(&p->send_mtx) != 0 || os_cond_init(&p->cond) != 0) {
		free(p);
		return XRT_ERROR_THREADING_INIT_FAILURE;
	}
	if (os_thread_init(&p->worker) != 0 || os_thread_start(&p->worker, worker_main, p) != 0) {
		os_cond_destroy(&p->cond);
		os_mutex_destroy(&p->send_mtx);
		os_mutex_destroy(&p->m);
		free(p);
		return XRT_ERROR_THREADING_INIT_FAILURE;
	}
	p->worker_started = true;
	if (os_thread_init(&p->sup_thread) != 0 || os_thread_start(&p->sup_thread, sup_main, p) != 0) {
		p->have_gpu = false; // on failure the caller keeps its gpu ops
		struct conv_host *b = &p->base;
		px_destroy(&b);
		return XRT_ERROR_THREADING_INIT_FAILURE;
	}
	p->sup_started = true;
	*out_host = &p->base;
	return XRT_SUCCESS;
}

void
conv_host_proxy_request_describe(struct conv_host *h)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	if (!p->described) {
		p->want_describe = true;
		os_cond_broadcast(&p->cond);
	}
	os_mutex_unlock(&p->m);
}

void
conv_host_proxy_set_adapter(struct conv_host *h, uint64_t adapter_luid, const struct conv_host_proxy_gpu_ops *gpu)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	const bool changed = p->cfg.adapter_luid != adapter_luid;
	p->cfg.adapter_luid = adapter_luid;
	// The GPU lane opens only once the adapter is known; a lane already in use stays.
	// Latent limit: the lane's ops end with its glue (vk_conv_gpu / the D3D11
	// glue), so a glue torn down and recreated would leave this proxy on a dead
	// lane and every GPU result dropped until the service restarts. Today each
	// glue lives as long as the service; swapping lanes needs the worker thread
	// to hand over its open outputs first.
	bool adopted = false;
	if (gpu != NULL && !p->have_gpu) {
		p->gpu = *gpu;
		p->have_gpu = true;
		adopted = true;
	}
	// A live host on another adapter is restarted on this one (closed for
	// update: no crash accounting); an idle one picks it up at its next spawn.
	const bool restart = changed && p->proc != NULL && p->spawned_luid != adapter_luid;
	if (restart) {
		p->luid_restart = true; // the supervisor thread ends it (it owns the process)
		os_cond_broadcast(&p->cond);
	}
	os_mutex_unlock(&p->m);
	if (gpu != NULL && !adopted && gpu->destroy != NULL) {
		gpu->destroy(gpu->ud);
	}
	if (restart) {
		U_LOG_W("[conv:%s] service adapter is %llx: restarting the host on it", p->provider_id,
		        (unsigned long long)adapter_luid);
	}
}

void
conv_host_proxy_config_changed(struct conv_host *h)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	struct conv_supervisor_status st;
	conv_supervisor_get_status(&p->sup, &st);
	conv_supervisor_config_changed(&p->sup, now_ns());
	os_cond_broadcast(&p->cond);
	os_mutex_unlock(&p->m);
	if (st.state == CONV_SUP_UPDATING || st.state == CONV_SUP_FAILED) {
		U_LOG_W("[conv:%s] registration changed: the host may respawn (%s gate cleared)", p->provider_id,
		        conv_supervisor_state_str(st.state));
	}
}

void
conv_host_proxy_restart_when_idle(struct conv_host *h)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	if (p->proc != NULL) {
		p->idle_restart = true;
		idle_restart_locked(p); // idle now: nothing sent after this call may reach the old host
		os_cond_broadcast(&p->cond);
	}
	os_mutex_unlock(&p->m);
}

bool
conv_host_proxy_rebind(struct conv_host *h, const char *provider_binary, bool replaced)
{
	struct proxy *p = px(h);
	if (provider_binary == NULL || provider_binary[0] == '\0') {
		return false;
	}
	char next[sizeof(p->provider_binary)];
	conv_host_wire_set_str(next, sizeof(next), provider_binary);
	os_mutex_lock(&p->m);
	if (strcmp(p->provider_binary, next) == 0 && !replaced) {
		os_mutex_unlock(&p->m);
		return false;
	}
	memcpy(p->provider_binary, next, sizeof(p->provider_binary));
	// What the proxy knows describes the previous binary: describe the new
	// one at its first spawn, and ask for that spawn (demand_locked).
	p->described = false;
	p->want_describe = true;
	// #2798: what the previous binary's last start reported (its probe
	// declined, ...) says nothing about this one.
	p->load_failure = 0;
	// #2793: the row was re-read; a spawn held on it may go (mutex permitting).
	p->reg_pending = false;
	p->reg_gen++;
	conv_supervisor_set_maintenance(&p->sup, p->maintenance_held);
	// A host still up is running the previous binary (Restart Manager did not
	// reach it): the supervisor thread ends it as closed for update -- the
	// adapter-change path (no backoff, no crash accounting, respawn owed).
	const bool alive = p->proc != NULL;
	if (alive) {
		p->luid_restart = true;
	}
	os_cond_broadcast(&p->cond);
	os_mutex_unlock(&p->m);
	U_LOG_W("[conv:%s] registration rebound: the next host spawn loads %s%s", p->provider_id, next,
	        alive ? "; closing the host still running the previous binary (closed for update)" : "");
	return true;
}

void
conv_host_proxy_set_registration_pending(struct conv_host *h, bool pending)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	const bool changed = p->reg_pending != pending;
	p->reg_pending = pending;
	p->reg_gen++;
	conv_supervisor_set_maintenance(&p->sup, p->maintenance_held || pending);
	os_cond_broadcast(&p->cond);
	os_mutex_unlock(&p->m);
	if (changed) {
		U_LOG_W("[conv:%s] registration %s", p->provider_id,
		        pending ? "is not current: no host spawn until it is re-read"
		                : "re-read: host spawns may resume");
	}
}

bool
conv_host_proxy_registration_pending(struct conv_host *h)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	const bool pending = p->reg_pending;
	os_mutex_unlock(&p->m);
	return pending;
}

void
conv_host_proxy_get_binary(struct conv_host *h, char *buf, size_t size)
{
	struct proxy *p = px(h);
	if (buf == NULL || size == 0) {
		return;
	}
	os_mutex_lock(&p->m);
	(void)snprintf(buf, size, "%s", p->provider_binary);
	os_mutex_unlock(&p->m);
}

void
conv_host_proxy_maintenance_mutex_name(const char *provider_id, char *buf, size_t size)
{
	if (buf == NULL || size == 0) {
		return;
	}
	(void)snprintf(buf, size, "Global\\DisplayXR-ConvMaintenance-%s", provider_id != NULL ? provider_id : "");
}

void
conv_host_proxy_get_adapter(struct conv_host *h, uint64_t *out_spawned, uint64_t *out_hello)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	if (out_spawned != NULL) {
		*out_spawned = p->spawned_luid;
	}
	if (out_hello != NULL) {
		*out_hello = p->hello_luid;
	}
	os_mutex_unlock(&p->m);
}

void
conv_host_proxy_get_status(struct conv_host *h, struct conv_supervisor_status *out_status, long *out_pid)
{
	struct proxy *p = px(h);
	os_mutex_lock(&p->m);
	if (out_status != NULL) {
		conv_supervisor_get_status(&p->sup, out_status);
	}
	if (out_pid != NULL) {
		*out_pid = p->host_pid;
	}
	os_mutex_unlock(&p->m);
}
