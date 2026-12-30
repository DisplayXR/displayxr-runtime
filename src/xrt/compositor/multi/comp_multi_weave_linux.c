// Copyright 2026, DisplayXR
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave on the desktop-Linux service path (#1699 piece R2) — the
 *         Linux sibling of comp_multi_weave_macos.c (#759) and
 *         comp_multi_weave_android.c (#1036).
 * @ingroup comp_multi
 *
 * A window-bound weave service for present-owners on desktop Linux: the caller
 * hands the runtime pre-weave side-by-side (or v6 N-view) pixels plus
 * window-relative rect(s), and gets back a woven buffer it composites into its
 * own window. The caller NEVER weaves (ADR-007 / ADR-019) — the interlace is the
 * vendor DP's calibrated shader, behind the plug-in.
 *
 * Service topology: the desktop-Linux service runs null_compositor + comp_multi
 * (never vk_native). The engine takes the service's vk_bundle through
 * comp_target_service_get_vk (#1702) and builds ITS OWN display processor from
 * the active plug-in's Vulkan factory (`info.dp_factory_vk`), exactly like the
 * macOS / Android engines. The snap and the phase feed therefore go through
 * this engine's DP, not through any compositor's.
 *
 * Multi-screen (#2218 item 6): that DP weaves the system-default screen. A
 * window not wholly on it is woven per screen — each other screen's part by a
 * windowless per-screen DP from THAT screen's registry claimant
 * (comp_vk_native_segments, the in-process Vulkan compositor's manager), see
 * "Per-screen display processors" below and docs/architecture/comp-segments.md.
 *
 * Linux platform mapping (vs the Android original):
 *
 *  - Handles are fds (XRT_GRAPHICS_BUFFER_HANDLE_IS_FD,
 *    CONSUMED_BY_VULKAN_IMPORT). An fd is NOT an identity — every SCM_RIGHTS
 *    receive installs a new number — and carries no dims, format or tiling.
 *  - STAGE A: the plain-handle submit carries an OPAQUE_FD
 *    exported by the SAME driver on the SAME physical device. It is imported
 *    with the tree helper vk_create_image_from_native. The image parameters are
 *    a fixed contract (see WEAVE_STAGE_A_BITS / WEAVE_VK_FORMAT below); the
 *    extent is inferred from the submit (see weave_stage_a_input_dims), and the
 *    allocation size is probed with lseek(fd, 0, SEEK_END).
 *  - STAGE B (R4 wire + R5 aux_vk vk_dmabuf.h): comp_multi_weave_submit_dmabuf
 *    takes a dma-buf with an explicit DRM format modifier + plane layout
 *    (vk_create_image_from_dmabuf; any modifier the device imports, LINEAR
 *    included — a failed non-LINEAR import is refused with one WARN, the
 *    cross-device signature; no copy tier), an optional sync_file acquire
 *    fence (imported TEMPORARY into acquire_sem and waited on the GPU; CPU
 *    poll fallback) and returns a per-frame release sync_file exported from
 *    release_sem. The output is a DRM-modifier dma-buf too
 *    (vk_create_exportable_dmabuf_image; driver-picked modifier, or LINEAR
 *    with DXR_WEAVE_OUTPUT_LINEAR=1), described by
 *    comp_multi_weave_export_output_dmabuf.
 *  - Stage B sync_file fences are switchable: DXR_LINUX_WEAVE_SYNC_FD (tri-state)
 *    decides whether acquire_sem / release_sem exist at all. Unset = ON, except
 *    on an NVIDIA service device (vendor 0x10de), where it defaults OFF and stage
 *    B runs the fallback the engine already has for a device without SYNC_FD
 *    (acquire fence CPU-polled, synchronous completion, release fd -1). Reason:
 *    on an RTX 4080 Laptop (driver 595.91.07, GNOME Wayland) the browser's
 *    inline-3D path ran at ~2 fps with the GPU-process main thread spinning in
 *    libnvidia-eglcore, and the raw-EGL-fence page path hit VK_ERROR_DEVICE_LOST
 *    on the first submit; the suspect is the EGL native fence <-> Vulkan
 *    SYNC_FD hand-off on that driver pair. Mesa (Intel) keeps the fences. `1`
 *    forces them on (the A/B), `0` forces them off anywhere. The init WARN names
 *    the path and the reason.
 *  - Output kind: one allocation, one kind. The first submit's path picks it
 *    (dma-buf submit -> dma-buf output, plain -> OPAQUE_FD); an export call of
 *    the other kind records the request, answers "nothing yet" and the next
 *    submit reallocates. (A single allocation exportable as both would need
 *    both handle types declared at creation, and OPAQUE_FD + DRM-modifier
 *    tiling is not a combination drivers promise.)
 *  - fd ownership (the handler hands the engine every received fd):
 *      1. every received input / overlay fd is closed by the engine exactly
 *         once, in the submit epilogue — on a cache hit, a miss, a refusal and
 *         an error alike; the acquire sync_file is consumed by the semaphore
 *         import (or the poll fallback), or closed on a refusal before it;
 *      2. an import never consumes the received fd: it is handed a dup(), which
 *         a successful import consumes (the driver owns it) and a failed import
 *         does not (the engine / vk_dmabuf helper closes it);
 *      3. the output is exported ONCE per allocation, cached in out_fd, and
 *         closed on release. The plain export_output hands the cached number
 *         out (its handler sends without closing); export_output_dmabuf hands
 *         out a FRESH dup() per call (its handler parks and closes it after the
 *         reply, #1712);
 *      4. the per-frame release sync_file is a new fd each frame; the handler
 *         sends it and closes it after the reply.
 *  - Queue-family ownership: the imported input / overlay are acquired from the
 *    producer's queue family and released back every frame (never the macOS
 *    GENERAL-only pattern), and so is the output. For a same-driver OPAQUE_FD
 *    that family is VK_QUEUE_FAMILY_EXTERNAL; for a stage-B dma-buf it is
 *    VK_QUEUE_FAMILY_FOREIGN_EXT (vk_dmabuf_cmd_acquire_foreign /
 *    _release_foreign). The layout across the boundary is GENERAL both sides.
 *  - Completion: stage A is SYNCHRONOUS — a bounded (1 s) fence wait before the
 *    IPC reply, so xrWeaveSubmitDXR returning IS the completion signal. Stage B
 *    with SYNC_FD semaphores is not: the release sync_file is the signal, and
 *    the NEXT submit waits the previous frame's fence (bounded) before it
 *    reuses a command buffer or evicts a cache slot — one frame in flight, no
 *    vkQueueWaitIdle in the steady state. export_fence reports none on either;
 *    fenceValue is a monotonic counter.
 *  - Window geometry: the caller publishes it (spec v7 XrWeaveWindowGeometryDXR,
 *    device pixels, desktop-absolute). A Linux service cannot derive it — on
 *    Wayland a client is never told its position, and the window owner is not
 *    necessarily the runtime client. It is fed to the DP every submit as a
 *    panel-relative present origin (`set_present_origin`, the slot the Linux
 *    vendor DP honours in-process), and serves window metrics (#1116).
 *
 * The weave itself is ONE process_atlas per submit — the same one-weave-per-frame
 * batch strategy as every other platform.
 */

#include "xrt/xrt_compositor.h"
#include "xrt/xrt_display_processor.h"
#include "xrt/xrt_display_processor_vk.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_handles.h"
#include "xrt/xrt_session.h"
#include "xrt/xrt_weave_dmabuf.h"

#include "os/os_time.h"
#include "os/os_xlib_lock.h"

#include "util/u_misc.h"
#include "util/u_logging.h"
#include "util/u_handles.h"
#include "util/u_debug.h"
#include "util/u_weave_span2d.h"
#include "util/u_weave_present_origin.h"
#include "util/u_weave_flat.h"
#include "util/u_weave_peer.h"
#include "util/u_weave_window_metrics.h"
#include "util/u_weave_screen_mask.h"
#include "util/u_weave_window_gate.h"
#include "util/u_wl_window_list.h"

#include "vk/vk_helpers.h"
#include "vk/vk_dmabuf.h"
#include "vk/vk_image_allocator.h"
#include "vk/vk_local2d_composite.h"

#include "comp_multi_private.h"
#include "comp_multi_weave_eye_pick.h" // ADR-067: whose display processor answers a locate

#ifdef COMP_MULTI_WEAVE_HAVE_SEGMENTS
#include "vk_native/comp_vk_native_segments.h" // #2218 item 6: per-screen DPs
#include "util/comp_weave_screens.h"
#endif

#ifdef XRT_OS_LINUX_DESKTOP

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// Kill-switch for the self-submitting-DP split submission (default ON) — the
// Android #1036 ordering fix, which applies to any DP that submits its own
// command buffer during process_atlas.
//! The window this client's calls act on (XR_DXR_weave v27, ADR-067): its
//! implicit window, or the window object it last selected.
#define MW(mc) MULTI_WEAVE(mc)

DEBUG_GET_ONCE_BOOL_OPTION(dxr_linux_weave_split, "DXR_LINUX_WEAVE_SPLIT", true)

// Stage B output modifier policy (default OFF = driver-pick from every modifier
// the device can export for the output format + usage). ON forces
// {DRM_FORMAT_MOD_LINEAR}: the one layout every importer (EGL on another GPU,
// the CPU) can read, at the cost of bandwidth on a tiled/compressed-capable GPU.
DEBUG_GET_ONCE_BOOL_OPTION(dxr_weave_output_linear, "DXR_WEAVE_OUTPUT_LINEAR", false)

// Stage B sync_file fences (tri-state). AUTO (unset) = SYNC_FD semaphores ON,
// except on an NVIDIA service device (vendor 0x10de), where they are OFF and
// stage B runs the CPU-poll + synchronous fallback; 1 forces them ON, 0 OFF.
// See the file header (stage B sync_file fences) for why NVIDIA defaults off.
DEBUG_GET_ONCE_TRISTATE_OPTION(dxr_linux_weave_sync_fd, "DXR_LINUX_WEAVE_SYNC_FD")

// Stage timers for the stage-B (dma-buf) submit: DXR_LINUX_WEAVE_STAGE_LOG=<n>
// logs the mean and max of each stage every n submits (at most once a second);
// unset or 0 and not even a clock is read. Wall time on the IPC thread, so a stage that ends in a wait
// carries that wait -- which is what the present-owner pays before its reply.
// The state is per thread: a submit begins and ends on its client's IPC
// thread, and two clients' submits run under different weave mutexes.
DEBUG_GET_ONCE_NUM_OPTION(dxr_linux_weave_stage_log, "DXR_LINUX_WEAVE_STAGE_LOG", 0)

// Lifted rects complete after the IPC reply of a synchronous weave, on their own
// thread (default ON). 0 completes them before the reply, as before (the A/B).
DEBUG_GET_ONCE_BOOL_OPTION(dxr_linux_weave_lift_async, "DXR_LINUX_WEAVE_LIFT_ASYNC", true)

//! The stage log's floor between two lines (it is a U_LOG_W: visible by default).
#define WEAVE_STAGE_LOG_MIN_INTERVAL_NS 1000000000LL

enum weave_stage
{
	WST_JOIN,    //!< waiting for the previous frame's deferred lift completion
	WST_PREV,    //!< the previous frame's fence (stage-B async completion)
	WST_IMPORT,  //!< input / overlay dma-buf import (cache)
	WST_ACQUIRE, //!< the client's acquire sync_file (CPU poll without SYNC_FD)
	WST_RECORD,  //!< record + vkQueueSubmit of the weave (lift snapshot, DP)
	WST_GPU,     //!< waiting the weave fence (synchronous completion)
	WST_LIFT,    //!< comp_multi_weave_lift_complete (snapshot -> conversion)
	WST_TAIL,    //!< the rest, up to the return
	WST_COUNT,
};

static const char *const weave_stage_names[WST_COUNT] = {"join",   "prev", "import", "acquire",
                                                         "record", "gpu",  "lift",   "tail"};

static _Thread_local struct
{
	bool active;
	int64_t start_ns, mark_ns, last_start_ns, last_log_ns;
	int64_t cur[WST_COUNT];
	int64_t sum[WST_COUNT], max[WST_COUNT];
	int64_t sum_total, max_total, sum_interval, max_interval;
	uint32_t n, n_interval, n_failed;
} g_wst;

static void
weave_stage_begin(void)
{
	if (debug_get_num_option_dxr_linux_weave_stage_log() <= 0) {
		return;
	}
	const int64_t now = os_monotonic_get_ns();
	if (g_wst.last_start_ns != 0) {
		const int64_t iv = now - g_wst.last_start_ns;
		g_wst.sum_interval += iv;
		g_wst.max_interval = iv > g_wst.max_interval ? iv : g_wst.max_interval;
		g_wst.n_interval++;
	}
	g_wst.last_start_ns = now;
	g_wst.start_ns = now;
	g_wst.mark_ns = now;
	memset(g_wst.cur, 0, sizeof(g_wst.cur));
	g_wst.active = true;
}

static void
weave_stage_mark(enum weave_stage s)
{
	if (!g_wst.active) {
		return;
	}
	const int64_t now = os_monotonic_get_ns();
	g_wst.cur[s] += now - g_wst.mark_ns;
	g_wst.mark_ns = now;
}

static void
weave_stage_end(struct multi_compositor *mc, bool ok)
{
	if (!g_wst.active) {
		return;
	}
	weave_stage_mark(WST_TAIL);
	g_wst.active = false;
	const int64_t total = g_wst.mark_ns - g_wst.start_ns;
	for (int i = 0; i < WST_COUNT; i++) {
		g_wst.sum[i] += g_wst.cur[i];
		g_wst.max[i] = g_wst.cur[i] > g_wst.max[i] ? g_wst.cur[i] : g_wst.max[i];
	}
	g_wst.sum_total += total;
	g_wst.max_total = total > g_wst.max_total ? total : g_wst.max_total;
	g_wst.n_failed += ok ? 0u : 1u;
	const int64_t every = debug_get_num_option_dxr_linux_weave_stage_log();
	if (++g_wst.n < (uint32_t)(every > 0 ? every : 1)) {
		return;
	}
	// At most one line a second, whatever n is (=1 would warn per submit);
	// the means then cover every submit since the last line.
	if (g_wst.last_log_ns != 0 && g_wst.mark_ns - g_wst.last_log_ns < WEAVE_STAGE_LOG_MIN_INTERVAL_NS) {
		return;
	}
	char line[512];
	int at = 0;
	const double n = (double)g_wst.n;
	for (int i = 0; i < WST_COUNT && at < (int)sizeof(line); i++) {
		at += snprintf(line + at, sizeof(line) - (size_t)at, "%s%s %.2f (max %.2f)", i ? ", " : "",
		               weave_stage_names[i], (double)g_wst.sum[i] / n / 1e6, (double)g_wst.max[i] / 1e6);
	}
	const double iv = g_wst.n_interval > 0 ? (double)g_wst.sum_interval / g_wst.n_interval / 1e6 : 0.0;
	// The deferred lift completions since the last line (lift_oth's own stats).
	uint32_t an = 0;
	int64_t asum = 0, amax = 0, jsum = 0;
	if (MW(mc)->lift_oth_initialized) {
		os_thread_helper_lock(&MW(mc)->lift_oth);
		an = MW(mc)->lift_async_n;
		asum = MW(mc)->lift_async_ns_sum;
		amax = MW(mc)->lift_async_ns_max;
		jsum = MW(mc)->lift_join_ns_sum;
		MW(mc)->lift_async_n = 0;
		MW(mc)->lift_async_ns_sum = 0;
		MW(mc)->lift_async_ns_max = 0;
		MW(mc)->lift_join_ns_sum = 0;
		os_thread_helper_unlock(&MW(mc)->lift_oth);
	}
	U_LOG_W(
	    "weave(#1699) stages: %u submits (%u failed), %.1f/s; submit %.2f ms (max %.2f) = %s | "
	    "between submit starts %.2f ms (max %.2f) | lift after the reply: %u, %.2f ms (max %.2f), "
	    "joined %.2f ms/submit",
	    g_wst.n, g_wst.n_failed, iv > 0.0 ? 1000.0 / iv : 0.0, (double)g_wst.sum_total / n / 1e6,
	    (double)g_wst.max_total / 1e6, line, iv, (double)g_wst.max_interval / 1e6, an,
	    an > 0 ? (double)asum / an / 1e6 : 0.0, (double)amax / 1e6, (double)jsum / n / 1e6);
	const int64_t keep_last = g_wst.last_start_ns;
	const int64_t logged_at = g_wst.mark_ns;
	memset(&g_wst, 0, sizeof(g_wst));
	g_wst.last_start_ns = keep_last;
	g_wst.last_log_ns = logged_at;
}

#define WEAVE_VENDOR_ID_NVIDIA 0x10de

/*
 *
 * Stage-A image contract.
 *
 */

/*!
 * BGRA8 UNORM end to end: the DP factory's target format, the output and the
 * stage-A input. The DP builds its render pass once, against this format.
 * (Stage B maps each dma-buf's DRM fourcc to its own VkFormat for the INPUT;
 * the output / DP format stays this.)
 */
#define WEAVE_VK_FORMAT VK_FORMAT_B8G8R8A8_UNORM

/*!
 * Usage every stage-A image is created with — on BOTH sides. A same-driver
 * OPAQUE_FD import of a dedicated allocation must be created with parameters
 * identical to the exporter's, so this set is part of the wire contract, not a
 * local choice: a producer renders into its input (COLOR) or uploads it
 * (TRANSFER_DST); the engine blits or samples it (TRANSFER_SRC / SAMPLED). The
 * output uses the same set, so the caller imports it with the same parameters.
 */
#define WEAVE_STAGE_A_BITS                                                                                             \
	((enum xrt_swapchain_usage_bits)(XRT_SWAPCHAIN_USAGE_COLOR | XRT_SWAPCHAIN_USAGE_SAMPLED |                     \
	                                 XRT_SWAPCHAIN_USAGE_TRANSFER_SRC | XRT_SWAPCHAIN_USAGE_TRANSFER_DST))

//! Bounded completion wait (Android #967b style): a wedged weaver must not hang
//! the caller's present thread forever behind a synchronous IPC call.
#define WEAVE_FENCE_TIMEOUT_NS (1000ULL * 1000ULL * 1000ULL)


/*
 *
 * Helpers.
 *
 */

static struct vk_bundle *
weave_get_vk(struct multi_compositor *mc)
{
	if (mc == NULL || mc->msc == NULL || mc->msc->target_service == NULL) {
		return NULL;
	}
	return comp_target_service_get_vk(mc->msc->target_service);
}

/*!
 * Serializes the lazy creation of every client's weave engine lock — a
 * file-static LEAF mutex (the Android #1387 d1 fix), never held while any other
 * lock is taken, so weave_ensure_mutex is safe under any caller's lock.
 */
static pthread_mutex_t g_weave_mutex_init_lock = PTHREAD_MUTEX_INITIALIZER;

//! Lazily create the per-client engine lock + the fd fields' -1 sentinels
//! (multi_compositor is zero-alloced, and 0 is a valid fd).
static void
weave_ensure_mutex(struct multi_compositor *mc)
{
	pthread_mutex_lock(&g_weave_mutex_init_lock);
	if (!MW(mc)->mutex_initialized) {
		os_mutex_init(&MW(mc)->mutex);
		MW(mc)->out_fd = -1;
		MW(mc)->mutex_initialized = true;
	}
	if (!MW(mc)->pub_mutex_initialized) {
		os_mutex_init(&MW(mc)->pub_mutex); // ADR-047 Amendment 10: the published copies
		MW(mc)->pub_mutex_initialized = true;
	}
	pthread_mutex_unlock(&g_weave_mutex_init_lock);
}

static void
weave_close_fd(int *fd)
{
	if (*fd >= 0) {
		close(*fd);
		*fd = -1;
	}
}

static void
weave_queue_wait_idle(struct vk_bundle *vk)
{
	vk_queue_lock(vk->main_queue);
	vk->vkQueueWaitIdle(vk->main_queue->queue);
	vk_queue_unlock(vk->main_queue);
}

//! The swapchain-create-info shape the tree's image helpers speak, for one 2D image.
static struct xrt_swapchain_create_info
weave_sci(uint32_t w, uint32_t h, VkFormat format, enum xrt_swapchain_usage_bits bits)
{
	struct xrt_swapchain_create_info info = {
	    .create = 0,
	    .bits = bits,
	    .format = (uint32_t)format,
	    .sample_count = 1,
	    .width = w,
	    .height = h,
	    .face_count = 1,
	    .array_size = 1,
	    .mip_count = 1,
	};
	return info;
}

/*!
 * Does @p fd still name the file (@p dev, @p ino)? Used after a failed import to
 * decide whether the dup it was handed is still ours to close: Vulkan never takes
 * ownership on a failed import, but a bind failure AFTER a successful allocation
 * (vk_alloc_and_bind_image_memory frees the memory) did consume it, and the
 * number may since have been reused by another thread. Closing only when the
 * number still names the same file keeps both cases correct.
 */
static bool
weave_fd_is_file(int fd, uint64_t dev, uint64_t ino)
{
	struct stat st;
	if (fd < 0 || fstat(fd, &st) != 0) {
		return false;
	}
	return (uint64_t)st.st_dev == dev && (uint64_t)st.st_ino == ino;
}

/*!
 * Stage A: import a same-driver OPAQUE_FD into a VkImage (+ full-image view).
 *
 * @p fd is BORROWED — it stays the caller's (the submit epilogue closes it). The
 * import is handed a dup(), per the ownership rules in the file header.
 */
static bool
weave_import_opaque_fd(struct vk_bundle *vk,
                       struct multi_compositor *mc,
                       int fd,
                       uint64_t dev,
                       uint64_t ino,
                       uint32_t w,
                       uint32_t h,
                       VkImage *out_image,
                       VkDeviceMemory *out_memory,
                       VkImageView *out_view,
                       const char *what)
{
	if (w == 0 || h == 0) {
		U_LOG_E(
		    "weave(#1699): %s import has zero dimensions — stage A infers them from the submit "
		    "(bind geometry for a batch submit, the packed grid for v6)",
		    what);
		return false;
	}

	/*
	 * Allocation size. vk_create_image_from_native rejects an import whose
	 * requirements exceed image_native->size. The fd carries its size only as
	 * a file size: a dma-buf (which is what Mesa hands out for OPAQUE_FD)
	 * answers lseek(SEEK_END); an fd that cannot be sized gets "unknown" (the
	 * check is then skipped and the driver's own requirement is used, which is
	 * exactly the allocation size for an identical same-driver image). The
	 * offset is shared with the producer's open file description, so it is
	 * put back.
	 */
	uint64_t size = UINT64_MAX;
	off_t end = lseek(fd, 0, SEEK_END);
	if (end > 0) {
		size = (uint64_t)end;
		(void)lseek(fd, 0, SEEK_SET);
	} else if (!MW(mc)->size_probe_warned) {
		MW(mc)->size_probe_warned = true;
		U_LOG_W(
		    "weave(#1699): lseek cannot size the %s fd (%s) — trusting the same-driver import's "
		    "own memory requirements",
		    what, end < 0 ? strerror(errno) : "size 0");
	}

	int import_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
	if (import_fd < 0) {
		U_LOG_E("weave(#1699): dup(%s fd) failed: %s", what, strerror(errno));
		return false;
	}

	struct xrt_swapchain_create_info info = weave_sci(w, h, WEAVE_VK_FORMAT, WEAVE_STAGE_A_BITS);
	struct xrt_image_native image_native = {
	    .handle = import_fd,
	    .size = size,
	    .use_dedicated_allocation = true,
	};

	VkImage image = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	VkResult ret = vk_create_image_from_native(vk, &info, &image_native, &image, &memory);
	if (ret != VK_SUCCESS) {
		// A failed import never takes ownership (Vulkan spec) — unless the
		// failure was a bind after a successful allocation; see the helper.
		if (weave_fd_is_file(import_fd, dev, ino)) {
			close(import_fd);
		}
		U_LOG_E("weave(#1699): vk_create_image_from_native(%s, OPAQUE_FD %ux%u) failed: %s", what, w, h,
		        vk_result_string(ret));
		return false;
	}
	// Success: the driver owns import_fd now.

	VkImageSubresourceRange range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .levelCount = 1,
	    .layerCount = 1,
	};
	VkImageView view = VK_NULL_HANDLE;
	ret = vk_create_view(vk, image, VK_IMAGE_VIEW_TYPE_2D, WEAVE_VK_FORMAT, range, &view);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1699): vk_create_view(%s) failed: %s", what, vk_result_string(ret));
		vk->vkDestroyImage(vk->device, image, NULL);
		vk->vkFreeMemory(vk->device, memory, NULL);
		return false;
	}

	*out_image = image;
	*out_memory = memory;
	*out_view = view;
	return true;
}

/*!
 * Stage B: import a dma-buf described by @p desc into a VkImage (+ view), with
 * its explicit DRM format modifier (vk_create_image_from_dmabuf).
 *
 * @p desc->fd is BORROWED, like the stage-A path: the helper is handed a dup(),
 * which it always consumes (Vulkan owns it on success, the helper closes it on
 * failure); the received fd is closed by the submit epilogue.
 *
 * A failed import of a non-LINEAR modifier is the cross-device signature (a
 * tiled / compressed layout from another GPU or driver never imports): ONE
 * WARN naming the modifier, then the submit is refused. No copy tier.
 */
static bool
weave_import_dmabuf(struct vk_bundle *vk,
                    struct multi_compositor *mc,
                    const struct xrt_weave_dmabuf_desc *desc,
                    VkImage *out_image,
                    VkDeviceMemory *out_memory,
                    VkImageView *out_view,
                    VkFormat *out_format,
                    const char *what)
{
	bool has_alpha = true;
	VkFormat format = vk_dmabuf_fourcc_to_vk_format(desc->drm_fourcc, &has_alpha);
	if (format == VK_FORMAT_UNDEFINED) {
		U_LOG_E("weave(#1699): %s dma-buf fourcc 0x%08x has no Vulkan format mapping", what, desc->drm_fourcc);
		return false;
	}

	struct xrt_weave_dmabuf_desc d = *desc;
	d.fd = fcntl(desc->fd, F_DUPFD_CLOEXEC, 0);
	if (d.fd < 0) {
		U_LOG_E("weave(#1699): dup(%s dma-buf fd) failed: %s", what, strerror(errno));
		return false;
	}

	VkImage image = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	VkResult ret = vk_create_image_from_dmabuf(vk, &d, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
	                                           &image, &memory, NULL);
	// d.fd is consumed either way (vk_dmabuf.h "always consumed").
	if (ret != VK_SUCCESS) {
		if (desc->drm_modifier != DRM_FORMAT_MOD_LINEAR) {
			if (!MW(mc)->modifier_refused_warned) {
				MW(mc)->modifier_refused_warned = true;
				U_LOG_W(
				    "weave(#1699): %s dma-buf import REFUSED: modifier 0x%016" PRIx64
				    " (fourcc 0x%08x, %ux%u, %u plane(s)) does not import on the service's device "
				    "(%s). "
				    "A tiled / compressed layout only imports on the GPU + driver that produced it: "
				    "render on the service's GPU, or hand over a LINEAR buffer. No copy fallback.",
				    what, desc->drm_modifier, desc->drm_fourcc, desc->width, desc->height,
				    desc->plane_count, vk_result_string(ret));
			}
		} else {
			U_LOG_E("weave(#1699): %s dma-buf import (LINEAR, fourcc 0x%08x %ux%u) failed: %s", what,
			        desc->drm_fourcc, desc->width, desc->height, vk_result_string(ret));
		}
		return false;
	}

	// X-variant fourccs carry an undefined fourth byte: sample it as 1.
	VkComponentMapping components = {
	    .r = VK_COMPONENT_SWIZZLE_IDENTITY,
	    .g = VK_COMPONENT_SWIZZLE_IDENTITY,
	    .b = VK_COMPONENT_SWIZZLE_IDENTITY,
	    .a = has_alpha ? VK_COMPONENT_SWIZZLE_IDENTITY : VK_COMPONENT_SWIZZLE_ONE,
	};
	VkImageSubresourceRange range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .levelCount = 1,
	    .layerCount = 1,
	};
	VkImageView view = VK_NULL_HANDLE;
	ret = vk_create_view_swizzle(vk, image, VK_IMAGE_VIEW_TYPE_2D, format, range, components, &view);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1699): vk_create_view(%s dma-buf) failed: %s", what, vk_result_string(ret));
		vk->vkDestroyImage(vk->device, image, NULL);
		vk->vkFreeMemory(vk->device, memory, NULL); // releases the dma-buf reference
		return false;
	}

	*out_image = image;
	*out_memory = memory;
	*out_view = view;
	*out_format = format;
	return true;
}

static void
weave_slot_release(struct vk_bundle *vk, struct comp_multi_weave_linux_slot *slot)
{
	if (slot->view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, slot->view, NULL);
	}
	if (slot->image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, slot->image, NULL);
	}
	if (slot->memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, slot->memory, NULL);
	}
	U_ZERO(slot);
}

/*!
 * A submit chained an overlay that could not be imported: it is REFUSED, and
 * the caller (holding the weave mutex, before anything is recorded) breaks out
 * of its submit with the woven output exactly as the previous accepted submit
 * left it. Parity with the D3D11 service, which refuses a submit whose
 * overlay it cannot open or acquire before it clears the output. A caller that
 * hands the whole of its 2D over as the overlay (a browser's whole-page
 * overlay) reads "accepted" as "composited", so an accepted submit that
 * silently dropped the overlay would show a frame with its 2D missing.
 *
 * Logged on the first refusal and then 1 in 300: the import helper already
 * names the cause (fourcc / modifier / import error) once per slot.
 */
static void
weave_overlay_refused(struct multi_compositor *mc)
{
	const uint32_t n = MW(mc)->overlay_refusals++;
	if (n == 0 || (n % 300) == 0) {
		U_LOG_W("weave: overlay import failed — submit REFUSED, woven output untouched (refusals=%u)", n + 1);
	}
}

/*!
 * The size a v4 overlay must have for this submit: the WINDOW the caller
 * presents, which the overlay is defined to cover 1:1 (XR_DXR_weave v4,
 * "window-sized premultiplied").
 *
 *  - batch (rect_count > 0): the input, whose extent IS the window client
 *    (and the woven output's) — @p in_w x @p in_h.
 *  - legacy single rect: the bound geometry's client size, else the rect's
 *    offset + extent (stage A infers the input the same way).
 *  - v6 N-view: the bound geometry's client size. The output is one content
 *    view there (window x the mode's view scale), so it is not a reference;
 *    without geometry there is none and the overlay is not checked.
 *
 * Returns false when there is no reference.
 */
static bool
weave_overlay_expected_dims(const struct multi_compositor *mc,
                            const struct xrt_weave_atlas_layout *layout,
                            uint32_t rect_count,
                            uint32_t in_w,
                            uint32_t in_h,
                            int32_t rect_x,
                            int32_t rect_y,
                            uint32_t rect_w,
                            uint32_t rect_h,
                            uint32_t *out_w,
                            uint32_t *out_h)
{
	*out_w = 0;
	*out_h = 0;
	if (layout == NULL || layout->view_count == 0) {
		if (rect_count > 0) {
			*out_w = in_w;
			*out_h = in_h;
		} else if (MW(mc)->have_geometry) {
			*out_w = MW(mc)->win_w;
			*out_h = MW(mc)->win_h;
		} else if (rect_x >= 0 && rect_y >= 0) {
			*out_w = (uint32_t)rect_x + rect_w;
			*out_h = (uint32_t)rect_y + rect_h;
		}
	} else if (MW(mc)->have_geometry) {
		*out_w = MW(mc)->win_w;
		*out_h = MW(mc)->win_h;
	}
	return *out_w != 0 && *out_h != 0;
}

/*!
 * Resize race: decide whether this submit's overlay is used. A producer that
 * resized its window keeps handing its old overlay buffer until it has
 * reallocated it; that buffer is the OLD window's size. Composited as if it
 * were window-sized it leaves a black margin and misplaced 2D (the runtime's
 * post-weave blend stretches it; the DP never sees it, its slot requires the
 * exact output size), and imported at the window's size it reads the wrong
 * memory layout. So a mismatched overlay is treated as ABSENT for the frame:
 * no DP offer, no post-weave blend, no off-panel / flat-region redraw — the
 * content is woven as if no overlay had been chained. The submit is NOT
 * refused (that would hold frames through every resize = stutter); refusal
 * stays reserved for an overlay that cannot be imported at all (#1825).
 *
 * @p stale: the caller's size test failed. @p ov_w / @p ov_h: the overlay's
 * real size, 0 x 0 when only its allocation is known (@p ov_bytes, stage A).
 * One WARN on entering the stale state and one on leaving it. Returns true
 * when the overlay is used.
 */
static bool
weave_overlay_gate(struct multi_compositor *mc,
                   bool stale,
                   uint32_t ov_w,
                   uint32_t ov_h,
                   uint64_t ov_bytes,
                   uint32_t exp_w,
                   uint32_t exp_h)
{
	if (stale) {
		if (!MW(mc)->overlay_stale) {
			MW(mc)->overlay_stale = true;
			MW(mc)->overlay_stale_frames = 0;
			if (ov_w != 0 && ov_h != 0) {
				U_LOG_W("weave: stale overlay %ux%u vs output %ux%u — ignored until it matches", ov_w,
				        ov_h, exp_w, exp_h);
			} else {
				U_LOG_W("weave: stale overlay (allocation %" PRIu64
				        " B, smaller than any %ux%u image) vs output %ux%u — ignored until it matches",
				        ov_bytes, exp_w, exp_h, exp_w, exp_h);
			}
		}
		MW(mc)->overlay_stale_frames++;
		// The DP's cached layer (v14) predates the ignored frames.
		MW(mc)->overlay_force_changed = true;
		return false;
	}
	if (MW(mc)->overlay_stale) {
		MW(mc)->overlay_stale = false;
		U_LOG_W("weave: overlay %ux%u matches the output again — composited (%u frame(s) ignored)", exp_w,
		        exp_h, MW(mc)->overlay_stale_frames);
	}
	return true;
}

/*!
 * Stage A: the real size of an OPAQUE_FD overlay. The plain-handle transport
 * carries no dimensions (the app-facing XrWeaveSubmitOverlaysDXR has none,
 * the fd has none), so its import size is INFERRED from the bound window —
 * which is exactly what goes wrong in a resize race. Two facts recover it:
 *
 *  - Identity: stage-A slots are keyed by the fd's inode, and our cached
 *    import keeps the allocation alive, so an inode already cached at W1 x H1
 *    IS a W1 x H1 buffer — an allocation never changes size. Exact, for every
 *    buffer the engine has seen.
 *  - Allocation size (unseen buffer): an fd smaller than @p exp_w x @p exp_h
 *    x 4 bytes cannot hold a window-sized BGRA8 image in any tiling.
 *
 * Returns true and @p out_w / @p out_h (0 x 0 = size unknown, only too
 * small: @p out_bytes) when the overlay is known NOT to be window-sized.
 */
static bool
weave_stage_a_overlay_stale(const struct comp_multi_weave_linux_slot *slots,
                            int fd,
                            uint32_t exp_w,
                            uint32_t exp_h,
                            uint32_t *out_w,
                            uint32_t *out_h,
                            uint64_t *out_bytes)
{
	*out_w = 0;
	*out_h = 0;
	*out_bytes = 0;
	struct stat st;
	if (fstat(fd, &st) != 0) {
		return false; // the import reports it
	}
	for (uint32_t i = 0; i < COMP_MULTI_WEAVE_LINUX_SLOTS; i++) {
		const struct comp_multi_weave_linux_slot *s = &slots[i];
		if (s->used && s->buffer_id == 0 && s->dev == (uint64_t)st.st_dev && s->ino == (uint64_t)st.st_ino) {
			*out_w = s->w;
			*out_h = s->h;
			return s->w != exp_w || s->h != exp_h;
		}
	}
	const off_t end = lseek(fd, 0, SEEK_END);
	if (end <= 0) {
		return false; // cannot be sized: the import decides
	}
	(void)lseek(fd, 0, SEEK_SET); // the offset is shared with the producer
	*out_bytes = (uint64_t)end;
	return (uint64_t)end < (uint64_t)exp_w * exp_h * 4u;
}

static void
weave_slots_release_all(struct vk_bundle *vk, struct comp_multi_weave_linux_slot *slots)
{
	for (uint32_t i = 0; i < COMP_MULTI_WEAVE_LINUX_SLOTS; i++) {
		if (slots[i].used) {
			weave_slot_release(vk, &slots[i]);
		}
	}
}

/*!
 * Look @p fd up in @p slots, importing it on a miss. Returns the slot to read
 * from, or NULL. @p fd stays BORROWED either way (closed by the submit
 * epilogue): a hit needs nothing from it, a miss hands the import a dup.
 *
 * @p desc selects the import: NULL = stage-A OPAQUE_FD (@p w x @p h inferred
 * from the submit), non-NULL = stage-B dma-buf (dims, fourcc, modifier and
 * plane layout from the descriptor; @p w / @p h are its dims).
 *
 * Key: the caller's buffer id when non-zero (stage B, authoritative), else the
 * fd's file (st_dev, st_ino) — every SCM_RIGHTS receive of one buffer is the
 * same open file description, so the same inode. Our cached import keeps the
 * underlying memory alive, so its inode cannot be recycled for another buffer
 * while the slot exists. A hit with a different extent / format / modifier /
 * kind (the producer reallocated at the same identity) re-imports into that
 * slot.
 *
 * Eviction needs no queue idle: every submit first waits the previous frame's
 * fence (weave_wait_prev_frame), and one frame is in flight at most, so the
 * frame that last used any slot has completed by the time we get here.
 */
static struct comp_multi_weave_linux_slot *
weave_cache_acquire(struct vk_bundle *vk,
                    struct multi_compositor *mc,
                    struct comp_multi_weave_linux_slot *slots,
                    int fd,
                    const struct xrt_weave_dmabuf_desc *desc,
                    uint32_t w,
                    uint32_t h,
                    const char *what)
{
	struct stat st;
	if (fstat(fd, &st) != 0) {
		U_LOG_E("weave(#1699): fstat(%s fd %d) failed: %s", what, fd, strerror(errno));
		return NULL;
	}
	const uint64_t dev = (uint64_t)st.st_dev;
	const uint64_t ino = (uint64_t)st.st_ino;
	const uint64_t buffer_id = desc != NULL ? desc->buffer_id : 0;
	const uint64_t tick = ++MW(mc)->slot_clock;

	const uint32_t want_family = desc != NULL ? VK_QUEUE_FAMILY_FOREIGN_EXT : VK_QUEUE_FAMILY_EXTERNAL;
	const uint32_t want_fourcc = desc != NULL ? desc->drm_fourcc : 0;
	const uint64_t want_modifier = desc != NULL ? desc->drm_modifier : 0;

	struct comp_multi_weave_linux_slot *victim = NULL;
	for (uint32_t i = 0; i < COMP_MULTI_WEAVE_LINUX_SLOTS; i++) {
		struct comp_multi_weave_linux_slot *s = &slots[i];
		if (!s->used) {
			if (victim == NULL || victim->used) {
				victim = s; // prefer an empty slot
			}
			continue;
		}
		const bool same =
		    buffer_id != 0 ? s->buffer_id == buffer_id : (s->buffer_id == 0 && s->dev == dev && s->ino == ino);
		if (same) {
			if (s->w == w && s->h == h && s->ext_queue_family == want_family &&
			    s->drm_fourcc == want_fourcc && s->drm_modifier == want_modifier) {
				s->last_used = tick;
				return s; // hit
			}
			victim = s; // same buffer identity, new extent / layout: re-import in place
			break;
		}
		if (victim == NULL || (victim->used && s->last_used < victim->last_used)) {
			victim = s; // LRU
		}
	}

	if (victim->used) {
		weave_slot_release(vk, victim); // its last frame has completed (see above)
	}

	VkImage image = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	VkImageView view = VK_NULL_HANDLE;
	VkFormat format = WEAVE_VK_FORMAT;
	if (desc != NULL) {
		if (!weave_import_dmabuf(vk, mc, desc, &image, &memory, &view, &format, what)) {
			return NULL;
		}
	} else if (!weave_import_opaque_fd(vk, mc, fd, dev, ino, w, h, &image, &memory, &view, what)) {
		return NULL;
	}

	victim->used = true;
	victim->buffer_id = buffer_id;
	victim->dev = dev;
	victim->ino = ino;
	victim->image = image;
	victim->memory = memory;
	victim->view = view;
	victim->w = w;
	victim->h = h;
	victim->format = format;
	victim->drm_fourcc = want_fourcc;
	victim->drm_modifier = want_modifier;
	victim->ext_queue_family = want_family;
	victim->first_use = true;
	victim->last_used = tick;
	// Lifecycle WARN for the first imports only: a producer that hands a new
	// buffer every frame (no pool) would otherwise log per frame.
	const bool log_warn = MW(mc)->imports_logged < 16;
	if (log_warn) {
		MW(mc)->imports_logged++;
	}
	if (!log_warn) {
		U_LOG_I("weave(#1699): %s import cached (%s %ux%u)", what, desc != NULL ? "dma-buf" : "OPAQUE_FD", w,
		        h);
	} else if (desc != NULL) {
		U_LOG_W("weave(#1699): %s import cached (dma-buf %ux%u fourcc 0x%08x modifier 0x%016" PRIx64
		        ", %s %" PRIu64 ")",
		        what, w, h, want_fourcc, want_modifier, buffer_id != 0 ? "buffer id" : "inode",
		        buffer_id != 0 ? buffer_id : ino);
	} else {
		U_LOG_W("weave(#1699): %s import cached (OPAQUE_FD %ux%u, inode %" PRIu64 ")", what, w, h, ino);
	}
	return victim;
}

/*!
 * Stage A: the extent of the OPAQUE_FD input. An fd carries no dims and the
 * plain-handle wire carries none either, so they are inferred from the
 * submit's layout contract:
 *
 *  - v6 N-view: the packed grid (tile_columns x content_view_w by tile_rows x
 *    content_view_h) — i.e. stage A supports the zero-copy case only, where
 *    the atlas the caller allocated is exactly the packed region. A
 *    worst-case-sized atlas needs its extent on the wire (stage B descriptor).
 *  - batch (rect_count > 0): the input is window-client-sized, so the bound
 *    geometry's client size. Without geometry, the rects' bounding box.
 *  - legacy single rect: the geometry's client size, else rect offset+extent.
 */
static void
weave_stage_a_input_dims(struct multi_compositor *mc,
                         int32_t rect_x,
                         int32_t rect_y,
                         uint32_t rect_w,
                         uint32_t rect_h,
                         uint32_t rect_count,
                         const struct xrt_rect *rects,
                         const struct xrt_weave_atlas_layout *layout,
                         uint32_t *out_w,
                         uint32_t *out_h)
{
	*out_w = 0;
	*out_h = 0;
	if (layout != NULL && layout->view_count > 0) {
		*out_w = layout->tile_columns * layout->content_view_w;
		*out_h = layout->tile_rows * layout->content_view_h;
		return;
	}
	if (MW(mc)->have_geometry) {
		*out_w = MW(mc)->win_w;
		*out_h = MW(mc)->win_h;
		return;
	}
	if (rect_count > 0 && rects != NULL) {
		int64_t max_x = 0, max_y = 0;
		for (uint32_t i = 0; i < rect_count; i++) {
			int64_t rx = (int64_t)rects[i].offset.w + rects[i].extent.w; // offset.w/h hold x/y
			int64_t ry = (int64_t)rects[i].offset.h + rects[i].extent.h;
			max_x = rx > max_x ? rx : max_x;
			max_y = ry > max_y ? ry : max_y;
		}
		*out_w = max_x > 0 ? (uint32_t)max_x : 0;
		*out_h = max_y > 0 ? (uint32_t)max_y : 0;
		return;
	}
	if (rect_x >= 0 && rect_y >= 0) {
		*out_w = (uint32_t)rect_x + rect_w;
		*out_h = (uint32_t)rect_y + rect_h;
	}
}

//! Plain device-local image + view (the SBS scratch atlas / the v6 crop staging).
static bool
weave_create_local(
    struct vk_bundle *vk, uint32_t w, uint32_t h, VkImage *out_image, VkDeviceMemory *out_memory, VkImageView *out_view)
{
	VkExtent2D extent = {.width = w, .height = h};
	// TRANSFER_SRC: a window woven per screen (#2218 item 6) crops each
	// segment's views OUT of this atlas and flat-blits from it, and the
	// #2207 capture reads the atlas back.
	// COLOR_ATTACHMENT: the weave-rect cursor (XR_DXR_cursor_depth v10) is
	// drawn into this atlas, blended, by a render pass of its own - only on a
	// submit that carries a cursor request.
	VkResult ret = vk_create_image_simple(vk, extent, WEAVE_VK_FORMAT,
	                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
	                                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
	                                      out_memory, out_image);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1699): vk_create_image_simple(%ux%u) failed: %s", w, h, vk_result_string(ret));
		return false;
	}

	VkImageSubresourceRange range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .levelCount = 1,
	    .layerCount = 1,
	};
	ret = vk_create_view(vk, *out_image, VK_IMAGE_VIEW_TYPE_2D, WEAVE_VK_FORMAT, range, out_view);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1699): vk_create_view(local) failed: %s", vk_result_string(ret));
		return false;
	}
	return true;
}

static void
weave_release_local(struct vk_bundle *vk, VkImage *image, VkDeviceMemory *memory, VkImageView *view)
{
	if (*view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, *view, NULL);
		*view = VK_NULL_HANDLE;
	}
	if (*image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, *image, NULL);
		*image = VK_NULL_HANDLE;
	}
	if (*memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, *memory, NULL);
		*memory = VK_NULL_HANDLE;
	}
}

/*!
 * Per-eye un-squeeze staging (struct comp_multi_weave_eye_stage): free one
 * slot's image. The caller guarantees no in-flight GPU work still reads it.
 */
static void
weave_eye_stage_release(struct vk_bundle *vk, struct comp_multi_weave_eye_stage *s)
{
	if (s->image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, s->image, NULL);
		s->image = VK_NULL_HANDLE;
	}
	if (s->memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, s->memory, NULL);
		s->memory = VK_NULL_HANDLE;
	}
	s->w = 0;
	s->h = 0;
	s->format = VK_FORMAT_UNDEFINED;
}

static void
weave_eye_stage_release_all(struct vk_bundle *vk, struct multi_compositor *mc)
{
	for (uint32_t i = 0; i < COMP_MULTI_WEAVE_EYE_STAGE_SLOTS; i++) {
		weave_eye_stage_release(vk, &MW(mc)->eye_stage[i][0]);
		weave_eye_stage_release(vk, &MW(mc)->eye_stage[i][1]);
	}
}

/*!
 * The staging image of rect @p slot / @p eye, EXACTLY @p w x @p h in @p format,
 * (re)allocated only when one of those changes (rects are stable frame to frame,
 * so steady state allocates nothing). VK_NULL_HANDLE on failure: the caller then
 * stretches straight out of the input (the pre-fix, edge-bleeding path) rather
 * than drop the rect. Called while recording, before this frame's first use.
 */
static VkImage
weave_eye_stage_get(struct vk_bundle *vk,
                    struct multi_compositor *mc,
                    uint32_t slot,
                    uint32_t eye,
                    uint32_t w,
                    uint32_t h,
                    VkFormat format)
{
	if (slot >= COMP_MULTI_WEAVE_EYE_STAGE_SLOTS || eye > 1 || w == 0 || h == 0) {
		return VK_NULL_HANDLE;
	}
	struct comp_multi_weave_eye_stage *s = &MW(mc)->eye_stage[slot][eye];
	if (s->image != VK_NULL_HANDLE && s->w == w && s->h == h && s->format == format) {
		return s->image;
	}
	if (s->image != VK_NULL_HANDLE) {
		// A resized rect (rare): an earlier submit whose fence wait timed out may
		// still read the old image — never free it under the GPU.
		weave_queue_wait_idle(vk);
		weave_eye_stage_release(vk, s);
	}

	VkExtent2D extent = {.width = w, .height = h};
	VkResult ret = vk_create_image_simple(vk, extent, format,
	                                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
	                                      &s->memory, &s->image);
	if (ret != VK_SUCCESS) {
		s->image = VK_NULL_HANDLE;
		s->memory = VK_NULL_HANDLE;
		static bool logged = false;
		if (!logged) {
			logged = true;
			U_LOG_E(
			    "weave(#1699): eye staging vk_create_image_simple(%ux%u) failed: %s — "
			    "stretching from the input (edge bleed)",
			    w, h, vk_result_string(ret));
		}
		return VK_NULL_HANDLE;
	}
	s->w = w;
	s->h = h;
	s->format = format;
	return s->image;
}

static void
weave_release_scratch(struct vk_bundle *vk, struct multi_compositor *mc)
{
	weave_eye_stage_release_all(vk, mc);
	comp_multi_weave_cursor_vk_invalidate_target(&MW(mc)->cursor_vk, vk); // its framebuffer names sbs_view
	weave_release_local(vk, &MW(mc)->sbs_image, &MW(mc)->sbs_memory, &MW(mc)->sbs_view);
	MW(mc)->sbs_w = 0;
	MW(mc)->sbs_h = 0;
}

static void
weave_release_crop(struct vk_bundle *vk, struct multi_compositor *mc)
{
	comp_multi_weave_cursor_vk_invalidate_target(&MW(mc)->cursor_vk, vk); // ... or crop_view
	weave_release_local(vk, &MW(mc)->crop_image, &MW(mc)->crop_memory, &MW(mc)->crop_view);
	MW(mc)->crop_w = 0;
	MW(mc)->crop_h = 0;
}

static void
weave_release_output(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (MW(mc)->out_fb != VK_NULL_HANDLE) {
		vk->vkDestroyFramebuffer(vk->device, MW(mc)->out_fb, NULL);
		MW(mc)->out_fb = VK_NULL_HANDLE;
	}
	if (MW(mc)->out_view != VK_NULL_HANDLE) {
		vk->vkDestroyImageView(vk->device, MW(mc)->out_view, NULL);
		MW(mc)->out_view = VK_NULL_HANDLE;
	}
	if (MW(mc)->out_image != VK_NULL_HANDLE) {
		vk->vkDestroyImage(vk->device, MW(mc)->out_image, NULL);
		MW(mc)->out_image = VK_NULL_HANDLE;
	}
	if (MW(mc)->out_memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, MW(mc)->out_memory, NULL);
		MW(mc)->out_memory = VK_NULL_HANDLE;
	}
	// The caller's copies (sent over SCM_RIGHTS) are theirs; ours goes here.
	weave_close_fd(&MW(mc)->out_fd);
	MW(mc)->out_is_dmabuf = false;
	U_ZERO(&MW(mc)->out_dmabuf);
	MW(mc)->out_dmabuf.fd = -1;
	MW(mc)->out_size = 0;
	MW(mc)->out_w = 0;
	MW(mc)->out_h = 0;
	MW(mc)->out_layout = VK_IMAGE_LAYOUT_UNDEFINED; // #1387: a fresh allocation starts undefined
}

//! Output view + framebuffer against the engine's render pass (both output kinds).
static bool
weave_create_output_view_fb(struct vk_bundle *vk, struct multi_compositor *mc, uint32_t w, uint32_t h)
{
	VkImageSubresourceRange range = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .levelCount = 1,
	    .layerCount = 1,
	};
	VkResult ret =
	    vk_create_view(vk, MW(mc)->out_image, VK_IMAGE_VIEW_TYPE_2D, WEAVE_VK_FORMAT, range, &MW(mc)->out_view);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1699): vk_create_view(output) failed: %s", vk_result_string(ret));
		return false;
	}

	VkFramebufferCreateInfo fb_ci = {
	    .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
	    .renderPass = MW(mc)->render_pass,
	    .attachmentCount = 1,
	    .pAttachments = &MW(mc)->out_view,
	    .width = w,
	    .height = h,
	    .layers = 1,
	};
	if (vk->vkCreateFramebuffer(vk->device, &fb_ci, NULL, &MW(mc)->out_fb) != VK_SUCCESS) {
		U_LOG_E("weave(#1699): vkCreateFramebuffer(output) failed");
		return false;
	}
	return true;
}

/*!
 * Stage A output: an OPAQUE_FD allocation from the tree's image allocator
 * (dedicated, TILING_OPTIMAL, WEAVE_STAGE_A_BITS) — readable by a same-driver
 * Vulkan / GL consumer on the same device — and its ONE exported fd.
 */
static bool
weave_create_output_opaque(struct vk_bundle *vk, struct multi_compositor *mc, uint32_t w, uint32_t h)
{
	struct xrt_swapchain_create_info info = weave_sci(w, h, WEAVE_VK_FORMAT, WEAVE_STAGE_A_BITS);
	struct vk_image_collection vkic;
	U_ZERO(&vkic);
	VkResult ret = vk_ic_allocate(vk, &info, 1, &vkic);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1699): output allocation (%ux%u, OPAQUE_FD) failed: %s", w, h, vk_result_string(ret));
		return false;
	}
	MW(mc)->out_image = vkic.images[0].handle;
	MW(mc)->out_memory = vkic.images[0].memory;
	MW(mc)->out_size = vkic.images[0].size;
	MW(mc)->out_w = w;
	MW(mc)->out_h = h;
	MW(mc)->out_is_dmabuf = false;

	xrt_graphics_buffer_handle_t fd = XRT_GRAPHICS_BUFFER_HANDLE_INVALID;
	ret = vk_get_native_handle_from_device_memory(vk, MW(mc)->out_memory, &fd);
	if (ret != VK_SUCCESS || fd < 0) {
		U_LOG_E("weave(#1699): output vkGetMemoryFdKHR failed: %s", vk_result_string(ret));
		return false;
	}
	MW(mc)->out_fd = fd;
	return weave_create_output_view_fb(vk, mc, w, h);
}

//! Usage of the stage-B dma-buf output: the DP renders it and the v4 overlay is
//! drawn over it (COLOR_ATTACHMENT); the rest mirrors the stage-A set so a
//! consumer's expectations do not depend on the output kind.
#define WEAVE_OUTPUT_DMABUF_USAGE                                                                                      \
	(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |          \
	 VK_IMAGE_USAGE_TRANSFER_DST_BIT)

/*!
 * Stage B output: a DRM-modifier dma-buf (vk_create_exportable_dmabuf_image),
 * its ONE exported fd (cached in out_fd for the allocation's lifetime; every
 * export hands out a dup) and its descriptor (modifier + plane layout + size).
 *
 * Modifier policy: by default the driver picks from EVERY modifier the device
 * can export for the output format + usage — on the #1699 spike's GPU that is a
 * compressed one, and a GL consumer re-imported it bit-exact. There is no
 * client modifier list on the wire yet, so "what the consumer can import" is
 * assumed to be "what this device exports", i.e. a same-device consumer.
 * DXR_WEAVE_OUTPUT_LINEAR=1 forces {LINEAR} for anything else.
 */
static bool
weave_create_output_dmabuf(struct vk_bundle *vk, struct multi_compositor *mc, uint32_t w, uint32_t h)
{
	const VkImageUsageFlags usage = WEAVE_OUTPUT_DMABUF_USAGE;
	uint64_t mods[32];
	uint32_t mod_count = 0;
	const bool force_linear = debug_get_bool_option_dxr_weave_output_linear();
	if (!force_linear) {
		struct vk_dmabuf_modifier_info infos[32];
		uint32_t n = 0;
		VkResult qret = vk_dmabuf_query_modifiers(vk, WEAVE_VK_FORMAT, usage, infos, ARRAY_SIZE(infos), &n);
		if (qret == VK_SUCCESS || qret == VK_INCOMPLETE) {
			n = n > ARRAY_SIZE(infos) ? ARRAY_SIZE(infos) : n;
			for (uint32_t i = 0; i < n; i++) {
				if (infos[i].exportable) {
					mods[mod_count++] = infos[i].modifier;
				}
			}
		}
	}

	struct xrt_weave_dmabuf_output_desc desc;
	U_ZERO(&desc);
	desc.fd = -1;
	VkResult ret = vk_create_exportable_dmabuf_image(vk, w, h, WEAVE_VK_FORMAT, usage, mod_count > 0 ? mods : NULL,
	                                                 mod_count, &desc, &MW(mc)->out_image, &MW(mc)->out_memory);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1699): output allocation (%ux%u, dma-buf, %u candidate modifier(s)) failed: %s", w, h,
		        mod_count, vk_result_string(ret));
		return false;
	}
	MW(mc)->out_fd = desc.fd; // the engine's one fd; export hands out dups
	MW(mc)->out_dmabuf = desc;
	MW(mc)->out_dmabuf.fd = -1;
	MW(mc)->out_size = desc.size;
	MW(mc)->out_w = w;
	MW(mc)->out_h = h;
	MW(mc)->out_is_dmabuf = true;
	// The first output is a WARN; a re-allocation follows every resize step.
	U_LOG_IFL((MW(mc)->out_allocs_logged == 0 ? U_LOGGING_WARN : U_LOGGING_INFO), u_log_get_global_level(),
	          "weave(#1699): output %ux%u is a dma-buf: fourcc 0x%08x modifier 0x%016" PRIx64
	          " (%s from %u), %u plane(s), plane0 offset %u stride %u, %" PRIu64 " bytes",
	          w, h, desc.drm_fourcc, desc.drm_modifier,
	          force_linear ? "DXR_WEAVE_OUTPUT_LINEAR" : (mod_count > 0 ? "driver-picked" : "LINEAR fallback"),
	          mod_count, desc.plane_count, desc.offsets[0], desc.strides[0], desc.size);
	return weave_create_output_view_fb(vk, mc, w, h);
}

static void
weave_destroy_sync_semaphores_of(struct vk_bundle *vk, struct multi_weave_linux *w)
{
	if (w->acquire_sem != VK_NULL_HANDLE) {
		vk->vkDestroySemaphore(vk->device, w->acquire_sem, NULL);
		w->acquire_sem = VK_NULL_HANDLE;
	}
	if (w->release_sem != VK_NULL_HANDLE) {
		vk->vkDestroySemaphore(vk->device, w->release_sem, NULL);
		w->release_sem = VK_NULL_HANDLE;
	}
}

static void
weave_destroy_sync_semaphores(struct vk_bundle *vk, struct multi_compositor *mc)
{
	weave_destroy_sync_semaphores_of(vk, MW(mc));
}

//! Replace acquire_sem with a fresh binary semaphore (after a frame that
//! imported a payload into it but never submitted the wait).
static void
weave_reset_acquire_sem(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (MW(mc)->acquire_sem == VK_NULL_HANDLE) {
		return;
	}
	vk->vkDestroySemaphore(vk->device, MW(mc)->acquire_sem, NULL);
	MW(mc)->acquire_sem = VK_NULL_HANDLE;
	VkSemaphoreCreateInfo sem_ci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
	if (vk->vkCreateSemaphore(vk->device, &sem_ci, NULL, &MW(mc)->acquire_sem) != VK_SUCCESS) {
		MW(mc)->acquire_sem = VK_NULL_HANDLE; // acquire fences fall back to the CPU poll
	}
}

/*
 *
 * Window objects (XR_DXR_weave v27, ADR-067).
 *
 * A client weaves its one implicit window (mc->weave: every call before v27,
 * nothing in this section runs for it) or window objects, never both. A window
 * object is a whole engine state of its own, a slot of mc->weave_windows:
 * display processor, output, fences, import caches, geometry, move-sync origin,
 * capture, cursor, lift. MW(mc) is the one the client selected, so every entry
 * point further down works on a window object without knowing it.
 *
 */

//! What this client weaves (see enum u_weave_session_kind).
static enum u_weave_session_kind
weave_session_kind(const struct multi_compositor *mc)
{
	// A client that created a window object weaves window objects for life,
	// also after it destroyed its last one.
	if (mc->weave_windows != NULL && mc->weave_windows->next_id != 0) {
		return U_WEAVE_SESSION_KIND_OBJECTS;
	}
	if (mc->weave.window_bound || mc->weave.have_geometry || mc->weave.engine_initialized) {
		return U_WEAVE_SESSION_KIND_IMPLICIT;
	}
	return U_WEAVE_SESSION_KIND_NONE;
}

/*!
 * A bind, a geometry or a submit that names no window: refused when this
 * client weaves window objects and none is selected, because it could only
 * mean the implicit window such a client must not have. (The state tracker
 * already answers XR_ERROR_VALIDATION_FAILURE; the wire is not trusted.)
 */
static bool
weave_unnamed_call_refused(struct multi_compositor *mc, const char *what)
{
	if (u_weave_session_unnamed_call_allowed(weave_session_kind(mc), mc->weave_cur != NULL)) {
		return false;
	}
	if (!mc->weave_windows->mixing_logged) {
		mc->weave_windows->mixing_logged = true;
		U_LOG_W(
		    "weave(v27): %s without a window REFUSED: this client weaves window objects, and a client weaves "
		    "its one implicit window or window objects, never both. Logged once.",
		    what);
	}
	return true;
}

static struct multi_weave_linux_window *
weave_window_find(const struct multi_compositor *mc, uint32_t window_id)
{
	struct multi_weave_linux_windows *ww = mc->weave_windows;
	for (uint32_t i = 0; ww != NULL && window_id != 0 && i < XRT_WEAVE_MAX_WINDOWS; i++) {
		if (ww->win[i].live && ww->win[i].st.win_id == window_id) {
			return &ww->win[i];
		}
	}
	return NULL;
}

/*!
 * THE SEAM for the display processor of one window. Today every window, the
 * implicit one included, gets an instance of its own from the active plug-in's
 * factory, so each weaves with its own phase and its own state. A variant in
 * which the windows of one screen share one instance would change only this
 * pair of functions (and would have to serialise the instance across the
 * windows' locks).
 */
static xrt_result_t
weave_window_dp_acquire(struct vk_bundle *vk, struct multi_compositor *mc, struct multi_weave_linux *w)
{
	xrt_dp_factory_vk_fn_t factory = (xrt_dp_factory_vk_fn_t)mc->msc->base.info.dp_factory_vk;
	if (factory == NULL) {
		U_LOG_E("weave(#1699): the active plug-in has no Vulkan DP factory — cannot weave");
		return XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	xrt_result_t xret =
	    factory(vk, (void *)(uintptr_t)w->cmd_pool, NULL /* window_handle */, (int32_t)WEAVE_VK_FORMAT, &w->dp);
	if (xret == XRT_SUCCESS && w->dp == NULL) {
		xret = XRT_ERROR_DEVICE_CREATION_FAILED;
	}
	return xret;
}

static void
weave_window_dp_release(struct multi_weave_linux *w)
{
	if (w->dp != NULL) {
		comp_multi_conv_eyes_retire((uint64_t)(uintptr_t)w->dp); // its eyes key (roadmap §5.2)
		xrt_display_processor_destroy(&w->dp);
	}
}

/*!
 * Apply a HARDWARE 2D/3D request to the engine's own DP and, once the DP
 * confirmed a CHANGE, tell this client's session (#961: the event follows the
 * DP, never the bookkeeping). Call with MW(mc)->mutex held and MW(mc)->dp
 * non-NULL. The vendor call is one lens-hint call (Leia: srLensDisable /
 * srLensEnable under the plug-in's own context lock), so it is cheap enough
 * for the IPC thread; the lock order weave.mutex -> vendor lock is the same one
 * every submit already takes (process_atlas runs under weave.mutex).
 *
 * A DP without a request_display_mode slot is mode-neutral (sim_display by
 * default): the request counts as accepted, as in the D3D11 service's
 * dp_request_display_mode_confirmed. A DP that HAS the slot and returns false
 * rejected it — nothing is recorded or reported, so the session never believes
 * in a panel state the hardware did not reach.
 *
 * The event carries the REQUESTED state once the DP accepted it (#961), never
 * a read-back: a vendor lens may switch asynchronously (Leia SR flips it via
 * its own LENS_ON/OFF events), so get_hardware_3d_state right after the
 * request can still report the old state. The read-back is logged as
 * information only. The DP call is timed, because it runs on the IPC thread
 * under weave.mutex (a slow vendor service stalls this client's submits).
 */
static bool
weave_apply_display_mode_locked(struct multi_compositor *mc, bool want_3d, const char *why)
{
	struct xrt_display_processor *dp = MW(mc)->dp;
	const bool has_slot = XRT_DP_HAS_SLOT(dp, request_display_mode) && dp->request_display_mode != NULL;
	const int64_t t0_ns = os_monotonic_get_ns();
	const bool accepted = has_slot ? xrt_display_processor_request_display_mode(dp, want_3d) : true;
	const double dp_ms = (double)(os_monotonic_get_ns() - t0_ns) / 1e6;
	const char *slow = dp_ms > 50.0 ? " (slow)" : "";
	if (!accepted) {
		U_LOG_W(
		    "weave(#1699): the display processor REJECTED hardware %s (%s) in %.1f ms%s — panel state "
		    "unchanged, no event sent",
		    want_3d ? "3D" : "2D", why, dp_ms, slow);
		return false;
	}

	const bool prev_3d = !MW(mc)->hw_2d_confirmed;
	MW(mc)->hw_2d_confirmed = !want_3d;
	if (prev_3d == want_3d) {
		// Already there as far as THIS client knows. The bring-up re-assert is
		// the one case where the panel may disagree (another client's 2D took
		// the lens), so it is logged once; every other re-assert stays silent.
		if (why != NULL && strstr(why, "bring-up") != NULL) {
			U_LOG_W("weave(#1699): hardware %s re-asserted (%s) on the weave engine's display processor (%s) in "
			        "%.1f ms%s",
			        want_3d ? "3D" : "2D", why,
			        has_slot ? "request_display_mode accepted" : "mode-neutral DP, nothing to switch", dp_ms,
			        slow);
		}
		return true;
	}

	// One WARN per transition (a human-rate event: a tab switch, a page's mode
	// choice), so a hardware run can be read from the journal alone. The
	// read-back is informational only (see above): it may lag the request.
	bool panel_3d = false;
	const bool have_readback = xrt_display_processor_get_hardware_3d_state(dp, &panel_3d);
	U_LOG_W(
	    "weave(#1699): hardware %s -> %s (%s) on the weave engine's display processor (%s) in %.1f ms%s; "
	    "DP readback: %s",
	    prev_3d ? "3D" : "2D", want_3d ? "3D" : "2D", why,
	    has_slot ? "request_display_mode accepted" : "mode-neutral DP, nothing to switch", dp_ms, slow,
	    have_readback ? (panel_3d ? "3D (may lag — the lens switches asynchronously)"
	                              : "2D (may lag — the lens switches asynchronously)")
	                  : "none (the DP has no get_hardware_3d_state)");

	union xrt_session_event xse = {0};
	xse.hardware_display_state_change.type = XRT_SESSION_EVENT_HARDWARE_DISPLAY_STATE_CHANGE;
	xse.hardware_display_state_change.hardware_display_3d = want_3d;
	const xrt_result_t xret = multi_compositor_push_event(mc, &xse);
	if (xret != XRT_SUCCESS) {
		U_LOG_W("weave(#1699): could not push the hardware-state event to the session: %d", xret);
	}
	return true;
}

/*!
 * One-time engine bring-up: command pool + two buffers, fence, render pass
 * (compatible with the DP's own — one BGRA8 color attachment), and the DP
 * instance from the plug-in's Vulkan factory.
 *
 * No main-thread hop: unlike the Android vendor SDK (Looper affinity), nothing
 * in the DP contract ties its creation to a thread (xrt_display_processor.h,
 * "Threads"), so the factory runs on the caller's thread: the IPC handler
 * thread for the implicit window, a window object's bring-up thread otherwise.
 *
 * Works on @p w alone (a window object's bring-up thread passes a scratch
 * state), so it may run while the client's thread uses the real one.
 */
static bool
weave_engine_bringup(struct vk_bundle *vk, struct multi_compositor *mc, struct multi_weave_linux *w)
{
	if (w->engine_initialized) {
		return true;
	}
	if (w->engine_failed) {
		return false; // one-shot: don't re-run a hopeless bring-up every frame
	}
	w->engine_failed = true; // cleared on success below

	VkCommandPoolCreateInfo pool_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
	    .queueFamilyIndex = vk->main_queue->family_index,
	    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
	};
	if (vk->vkCreateCommandPool(vk->device, &pool_info, NULL, &w->cmd_pool) != VK_SUCCESS) {
		U_LOG_E("weave(#1699): vkCreateCommandPool failed");
		return false;
	}
	VkCommandBufferAllocateInfo cb_info = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
	    .commandPool = w->cmd_pool,
	    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
	    .commandBufferCount = 1,
	};
	if (vk->vkAllocateCommandBuffers(vk->device, &cb_info, &w->cmd) != VK_SUCCESS ||
	    vk->vkAllocateCommandBuffers(vk->device, &cb_info, &w->cmd_post) != VK_SUCCESS) {
		U_LOG_E("weave(#1699): vkAllocateCommandBuffers failed");
		return false;
	}
	VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
	if (vk->vkCreateFence(vk->device, &fence_info, NULL, &w->fence) != VK_SUCCESS) {
		U_LOG_E("weave(#1699): vkCreateFence failed");
		return false;
	}

	// Render pass the output framebuffer is created against. Compatibility with
	// the DP's internal render pass only needs matching attachment count /
	// format / samples (load-store ops and layouts don't participate).
	VkAttachmentDescription color_attachment = {
	    .format = WEAVE_VK_FORMAT,
	    .samples = VK_SAMPLE_COUNT_1_BIT,
	    .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
	    .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
	    .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
	    .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
	    .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	    .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	};
	VkAttachmentReference color_ref = {.attachment = 0, .layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
	VkSubpassDescription subpass = {
	    .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
	    .colorAttachmentCount = 1,
	    .pColorAttachments = &color_ref,
	};
	VkRenderPassCreateInfo rp_info = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
	    .attachmentCount = 1,
	    .pAttachments = &color_attachment,
	    .subpassCount = 1,
	    .pSubpasses = &subpass,
	};
	if (vk->vkCreateRenderPass(vk->device, &rp_info, NULL, &w->render_pass) != VK_SUCCESS) {
		U_LOG_E("weave(#1699): vkCreateRenderPass failed");
		return false;
	}

	// The DP that weaves: this engine's own instance from the active plug-in's
	// Vulkan factory — the service has no other DP to borrow (null_compositor
	// + comp_multi; vk_native is in-process only). Pure offscreen: no window.
	xrt_result_t xret = weave_window_dp_acquire(vk, mc, w);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("weave(#1699): Vulkan DP factory failed: %d", xret);
		return false;
	}

	// Stage B sync_file semaphores (vk_dmabuf.h). Optional: without them the
	// acquire fence is CPU-polled and completion stays synchronous, so a
	// failure here is not a failed bring-up.
	// DXR_LINUX_WEAVE_SYNC_FD gates them: AUTO = off on NVIDIA (file header).
	const bool sync_fd = vk_dmabuf_sync_fd_supported(vk);
	const enum debug_tristate_option sync_fd_opt = debug_get_tristate_option_dxr_linux_weave_sync_fd();
	VkPhysicalDeviceProperties pdp = {0};
	vk->vkGetPhysicalDeviceProperties(vk->physical_device, &pdp);
	const bool is_nvidia = pdp.vendorID == WEAVE_VENDOR_ID_NVIDIA;
	const char *no_fence_reason = NULL;
	if (!sync_fd) {
		no_fence_reason = "none (device lacks SYNC_FD)";
	} else if (sync_fd_opt == DEBUG_TRISTATE_OFF) {
		no_fence_reason = "none (CPU poll + synchronous: DXR_LINUX_WEAVE_SYNC_FD=0)";
	} else if (sync_fd_opt == DEBUG_TRISTATE_AUTO && is_nvidia) {
		no_fence_reason = "none (CPU poll + synchronous: NVIDIA auto; DXR_LINUX_WEAVE_SYNC_FD=1 forces fences)";
	}
	if (no_fence_reason == NULL) {
		VkSemaphoreCreateInfo sem_ci = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
		if (vk->vkCreateSemaphore(vk->device, &sem_ci, NULL, &w->acquire_sem) != VK_SUCCESS ||
		    vk_create_exportable_sync_fd_semaphore(vk, &w->release_sem) != VK_SUCCESS) {
			U_LOG_W("weave(#1699): sync_file semaphores could not be created — stage B stays synchronous");
			weave_destroy_sync_semaphores_of(vk, w);
			no_fence_reason = "none (CPU poll + synchronous: semaphore creation failed)";
		}
	}

	w->engine_initialized = true;
	w->engine_failed = false;
	U_LOG_W(
	    "weave(#1699): desktop-Linux weave engine initialized (BGRA8 output; OPAQUE_FD stage A: yes; dma-buf "
	    "stage B: %s; sync_file fences: %s; DP self-submitting=%d)",
	    vk_dmabuf_supported(vk) ? "yes" : "NO (device lacks dma-buf / DRM modifier / foreign queue)",
	    w->release_sem != VK_NULL_HANDLE
	        ? (sync_fd_opt == DEBUG_TRISTATE_ON ? "GPU (SYNC_FD semaphores: DXR_LINUX_WEAVE_SYNC_FD=1)"
	                                            : "GPU (SYNC_FD semaphores)")
	        : (no_fence_reason != NULL ? no_fence_reason : "none (CPU poll + synchronous)"),
	    (int)xrt_display_processor_is_self_submitting(w->dp));

	// Apply the client's standing wish now that the DP exists — BOTH ways.
	// "3D is the default" only holds while the vendor's weaver still owns the
	// lens. The service's display processor outlives every client (one SR
	// context for the process), and the first 2D request any client sent made
	// DisplayXR the owner of the lens preference (LeiaSR #266): from then on
	// nobody turns the lens back on unless we ask. A new present owner whose
	// 3D request arrived before its engine came up therefore found a 2D panel
	// and stayed there until a service restart (Show unit on 2.43.4, 2026-10-14:
	// close a browser -> "lens OFF", open the next -> "panel hardware -> 3D"
	// in the browser, nothing in the service, lens off). The DP decides what
	// the request means: a 3D wish on a weaver-owned lens is a no-op there
	// (leia_lens_owner_on_request), on an app-owned one it is srLensEnable.
	//
	// A window object has no display-mode wish (XR_DXR_weave v27): the 3D areas
	// its submits declare are its only say, and they reach a display processor
	// as the screen's mask (weave_mask_report). Nothing is asked here for it.
	if (w->win_object) {
		U_LOG_W("weave(v27) window %u (handle 0x%" PRIx64 "): its own display processor is up", w->win_id,
		        w->window_id);
		return true;
	}
	(void)weave_apply_display_mode_locked(mc, mc->hardware_display_3d,
	                                      mc->hardware_display_3d ? "standing 3D wish, re-asserted at engine bring-up"
	                                                              : "deferred request, applied at engine bring-up");
	return true;
}

//! The engine of the window this client's call acts on, brought up on the
//! calling thread when it is not up yet (the implicit window always; a window
//! object only when it has no bring-up thread).
static bool
weave_ensure_engine(struct vk_bundle *vk, struct multi_compositor *mc)
{
	return weave_engine_bringup(vk, mc, MW(mc));
}

/*!
 * Queue-family ownership transfer of a caller-owned image, in GENERAL on both
 * sides (the stage-A contract: the producer releases with oldLayout ==
 * newLayout == GENERAL, and so do we).
 *
 * @p acquire true = producer family -> ours (before the first read this frame);
 * false = ours -> producer family (after the last read).
 */
static void
weave_ownership_barrier(struct vk_bundle *vk,
                        VkCommandBuffer cmd,
                        VkImage image,
                        uint32_t ext_family,
                        bool acquire,
                        VkPipelineStageFlags our_stage,
                        VkAccessFlags our_access)
{
	const uint32_t ours = vk->main_queue->family_index;
	VkImageMemoryBarrier b = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = acquire ? 0 : our_access,
	    .dstAccessMask = acquire ? our_access : 0,
	    .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
	    .newLayout = VK_IMAGE_LAYOUT_GENERAL,
	    .srcQueueFamilyIndex = acquire ? ext_family : ours,
	    .dstQueueFamilyIndex = acquire ? ours : ext_family,
	    .image = image,
	    .subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1},
	};
	vk->vkCmdPipelineBarrier(cmd, acquire ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : our_stage,
	                         acquire ? our_stage : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 1,
	                         &b);
}

//! Plain same-family layout transition (no ownership change).
static void
weave_layout_barrier(struct vk_bundle *vk,
                     VkCommandBuffer cmd,
                     VkImage image,
                     VkImageLayout old_layout,
                     VkImageLayout new_layout,
                     VkAccessFlags src_access,
                     VkAccessFlags dst_access,
                     VkPipelineStageFlags src_stage,
                     VkPipelineStageFlags dst_stage)
{
	VkImageMemoryBarrier b = {
	    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
	    .srcAccessMask = src_access,
	    .dstAccessMask = dst_access,
	    .oldLayout = old_layout,
	    .newLayout = new_layout,
	    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
	    .image = image,
	    .subresourceRange = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1},
	};
	vk->vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}

/*!
 * Take a cached caller image from its producer's queue family for this frame's
 * reads (GENERAL on both sides; the caller transitions onward itself). A stage-B
 * dma-buf comes from VK_QUEUE_FAMILY_FOREIGN_EXT through the R5 helper; a
 * stage-A same-driver OPAQUE_FD from VK_QUEUE_FAMILY_EXTERNAL.
 */
static void
weave_acquire_slot(struct vk_bundle *vk,
                   VkCommandBuffer cmd,
                   const struct comp_multi_weave_linux_slot *slot,
                   VkPipelineStageFlags stage,
                   VkAccessFlags access)
{
	if (slot->ext_queue_family == VK_QUEUE_FAMILY_FOREIGN_EXT) {
		vk_dmabuf_cmd_acquire_foreign(vk, cmd, slot->image, VK_IMAGE_LAYOUT_GENERAL, stage, access);
	} else {
		weave_ownership_barrier(vk, cmd, slot->image, slot->ext_queue_family, true, stage, access);
	}
}

//! The release half of weave_acquire_slot (the image must be back in GENERAL).
static void
weave_release_slot(struct vk_bundle *vk,
                   VkCommandBuffer cmd,
                   const struct comp_multi_weave_linux_slot *slot,
                   VkPipelineStageFlags stage,
                   VkAccessFlags access)
{
	if (slot->ext_queue_family == VK_QUEUE_FAMILY_FOREIGN_EXT) {
		vk_dmabuf_cmd_release_foreign(vk, cmd, slot->image, VK_IMAGE_LAYOUT_GENERAL, stage, access);
	} else {
		weave_ownership_barrier(vk, cmd, slot->image, slot->ext_queue_family, false, stage, access);
	}
}

/*
 *
 * Deferred lift completion (MW(mc)->lift_oth; comp_multi_private.h).
 *
 * comp_multi_weave_lift_complete hands each lifted rect's snapshot to its
 * conversion stream: vk_conv_gpu_copy_from_vk, a submit + host wait of its
 * own under the glue's one-job-at-a-time lock. After a synchronous weave it
 * ran before the IPC reply, so the present-owner waited for it every frame:
 * 10-13 ms of a 16-20 ms submit at fullscreen 1080p on an RTX 3090 while the
 * conversion ran, which pinned the browser at 30 fps on a 60 Hz panel. It
 * needs only the weave's fence (waited before the reply), never the reply, so
 * it now runs on lift_oth while the present-owner renders its next frame.
 *
 */

static void *
weave_lift_thread(void *ptr)
{
	// The WINDOW's state, not the client's current one: this thread outlives a select.
	struct multi_weave_linux *w = (struct multi_weave_linux *)ptr;
	struct os_thread_helper *oth = &w->lift_oth;
	os_thread_helper_name(oth, "weave_lift");
	os_thread_helper_lock(oth);
	for (;;) {
		if (w->lift_job) {
			// A job queued before a stop still runs: _begin / _fini must
			// never find that frame in flight.
			os_thread_helper_unlock(oth);
			const int64_t t0 = os_monotonic_get_ns();
			comp_multi_weave_lift_complete(&w->lift);
			const int64_t dt = os_monotonic_get_ns() - t0;
			os_thread_helper_lock(oth);
			w->lift_job = false;
			w->lift_async_ns_sum += dt;
			w->lift_async_ns_max = dt > w->lift_async_ns_max ? dt : w->lift_async_ns_max;
			w->lift_async_n++;
			os_thread_helper_signal_locked(oth); // the joiner, if one waits
			continue;
		}
		if (!os_thread_helper_is_running_locked(oth)) {
			break;
		}
		os_thread_helper_wait_locked(oth);
	}
	os_thread_helper_unlock(oth);
	return NULL;
}

//! Wait for a deferred completion still queued or running (weave mutex held).
static void
weave_lift_join(struct multi_compositor *mc)
{
	if (!MW(mc)->lift_oth_initialized) {
		return;
	}
	struct os_thread_helper *oth = &MW(mc)->lift_oth;
	os_thread_helper_lock(oth);
	if (MW(mc)->lift_job) {
		const int64_t t0 = os_monotonic_get_ns();
		while (MW(mc)->lift_job) {
			os_thread_helper_wait_locked(oth);
		}
		MW(mc)->lift_join_ns_sum += os_monotonic_get_ns() - t0;
	}
	os_thread_helper_unlock(oth);
}

/*!
 * Queue the completion of the weave whose fence just signalled on lift_oth
 * (weave mutex held, nothing queued: every caller joined first). False = run
 * it inline (disabled, nothing lifted, or the thread could not start).
 */
static bool
weave_lift_defer(struct multi_compositor *mc)
{
	if (!MW(mc)->lift.in_flight || !debug_get_bool_option_dxr_linux_weave_lift_async()) {
		return false;
	}
	struct os_thread_helper *oth = &MW(mc)->lift_oth;
	if (!MW(mc)->lift_oth_initialized) {
		if (MW(mc)->lift_oth_failed) {
			return false; // tried once for this compositor: inline from now on
		}
		bool started = os_thread_helper_init(oth) == 0;
		if (started && os_thread_helper_start(oth, weave_lift_thread, MW(mc)) != 0) {
			os_thread_helper_destroy(oth);
			started = false;
		}
		if (!started) {
			// Latched, like engine_failed: not retried (and logged) per frame.
			MW(mc)->lift_oth_failed = true;
			U_LOG_W("weave(#1699): lift completion thread did not start — completing inline");
			return false;
		}
		MW(mc)->lift_oth_initialized = true;
		U_LOG_W(
		    "weave(#1699): lifted rects complete after the reply, on their own thread "
		    "(DXR_LINUX_WEAVE_LIFT_ASYNC=0 completes them before it)");
	}
	os_thread_helper_lock(oth);
	MW(mc)->lift_job = true;
	os_thread_helper_signal_locked(oth);
	os_thread_helper_unlock(oth);
	return true;
}

//! Teardown: finish a queued completion, then end the thread (weave mutex held).
static void
weave_lift_thread_fini(struct multi_compositor *mc)
{
	if (!MW(mc)->lift_oth_initialized) {
		return;
	}
	weave_lift_join(mc);
	os_thread_helper_destroy(&MW(mc)->lift_oth); // signals stop and joins
	MW(mc)->lift_oth_initialized = false;
}

/*!
 * Wait the previous frame's final fence if it is still pending (stage B
 * leaves it so; a timed-out stage-A wait does too). Bounded: a wedged GPU must
 * not hang the caller's present thread. Returns false when it is STILL not
 * signalled, in which case nothing it guards (command buffers, scratch, cache
 * slots, the output) may be touched, and the submit is refused.
 *
 * Joins a deferred lift completion first, so completions stay in order. With
 * @p defer_lift (the synchronous completion right before the IPC reply) this
 * frame's lift completion is queued on lift_oth instead of run here.
 *
 * Deliberately NOT under vk_queue_lock: a fence wait is not a queue operation,
 * and holding the service's queue lock for up to a second would stall every
 * other client's submits behind this one.
 */
static bool
weave_wait_prev_frame(struct vk_bundle *vk, struct multi_compositor *mc, bool defer_lift)
{
	weave_lift_join(mc);
	weave_stage_mark(WST_JOIN);
	if (!MW(mc)->fence_pending) {
		return true;
	}
	VkResult ret = vk->vkWaitForFences(vk->device, 1, &MW(mc)->fence, VK_TRUE, WEAVE_FENCE_TIMEOUT_NS);
	weave_stage_mark(WST_GPU);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1699): previous weave still not complete after 1 s (%s) — refusing this submit",
		        vk_result_string(ret));
		return false;
	}
	vk->vkResetFences(vk->device, 1, &MW(mc)->fence);
	MW(mc)->fence_pending = false;
	// XR_DXR_lift §6: that weave's lifted rects are done -- snapshots go to
	// their streams, profiles are read, pins drop (no-op without lifted rects).
	if (!defer_lift || !weave_lift_defer(mc)) {
		comp_multi_weave_lift_complete(&MW(mc)->lift);
	}
	weave_stage_mark(WST_LIFT);
	return true;
}

/*!
 * Acquire fence of a stage-B submit. With SYNC_FD semaphores it is imported
 * (temporarily) into acquire_sem and waited on the GPU by this frame's first
 * submit (*out_wait = true). Without them — or if the import fails — it is
 * polled on the CPU, bounded. @p fd is consumed on every path (-1 = none).
 * Returns false if the fence never signalled: the frame is refused.
 */
static bool
weave_take_acquire_fence(struct vk_bundle *vk, struct multi_compositor *mc, int fd, bool *out_wait)
{
	*out_wait = false;
	if (fd < 0) {
		return true; // the caller had already finished (the v9 contract)
	}
	if (MW(mc)->acquire_sem != VK_NULL_HANDLE) {
		// The helper always consumes what it is handed; keep the original for
		// the poll fallback should the import fail.
		int dup_fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
		if (dup_fd >= 0 && vk_semaphore_import_sync_fd(vk, MW(mc)->acquire_sem, dup_fd) == VK_SUCCESS) {
			close(fd);
			*out_wait = true;
			return true;
		}
		if (!MW(mc)->acquire_fallback_warned) {
			MW(mc)->acquire_fallback_warned = true;
			U_LOG_W("weave(#1699): acquire sync_file import failed — CPU-polling it instead");
		}
	}
	struct pollfd pfd = {.fd = fd, .events = POLLIN};
	int r;
	do {
		r = poll(&pfd, 1, (int)(WEAVE_FENCE_TIMEOUT_NS / 1000000ULL));
	} while (r < 0 && errno == EINTR);
	close(fd);
	if (r <= 0) {
		U_LOG_E("weave(#1699): acquire sync_file not signalled after 1 s (%s) — refusing this submit",
		        r == 0 ? "timeout" : strerror(errno));
		return false;
	}
	return true;
}

/*!
 * The present-owner's client origin on the panel, panel-relative DEVICE px —
 * the ONE origin both the DP phase slot (weave_feed_dp_geometry) and the
 * off-panel bands (weave_offpanel_bands) use, so the two never disagree.
 *
 * Not `win_x - display_screen_left`: the panel origin is in the X11
 * window-placement space, which under XWayland is the logical layout times
 * the X root's global scale, while the bound geometry is device px. The two
 * agree only when the X root scale equals the panel's scale (a 200 % panel on
 * a 2x root); at 125/150/175 % the difference fed the DP a phase hundreds of
 * px off — inverted eyes. u_weave_present_origin.h has the rule and
 * tests_aux_weave_present_origin pins it.
 */
static struct u_weave_panel_frame
weave_panel_frame(const struct multi_compositor *mc)
{
	// Read live, every submit: the service re-resolves this info when the
	// desktop layout changes (a hotplug, a live display-scale or arrangement
	// change, #2251), so a bound window follows without re-binding.
	const struct xrt_system_compositor_info *info = &mc->msc->base.info;
	const struct u_weave_panel_frame panel = {
	    .screen_left = info->display_screen_left,
	    .screen_top = info->display_screen_top,
	    .desktop_w = info->display_desktop_width,
	    .desktop_h = info->display_desktop_height,
	    .native_w = info->display_desktop_native_width,
	    .native_h = info->display_desktop_native_height,
	    .scale = (double)info->display_desktop_scale,
	};
	return panel;
}

static enum u_weave_origin_source
weave_panel_relative_origin_in(const struct multi_compositor *mc,
                               const struct u_weave_panel_frame *panel,
                               int32_t *out_x,
                               int32_t *out_y)
{
	const struct xrt_weave_logical_origin *lo = &MW(mc)->win_logical;
	return u_weave_panel_relative_origin(panel, MW(mc)->win_x, MW(mc)->win_y, lo->valid, lo->x, lo->y, lo->scale,
	                                     out_x, out_y);
}

static enum u_weave_origin_source
weave_panel_relative_origin(struct multi_compositor *mc, int32_t *out_x, int32_t *out_y)
{
	const struct u_weave_panel_frame panel = weave_panel_frame(mc);
	return weave_panel_relative_origin_in(mc, &panel, out_x, out_y);
}

/*!
 * Per-window weave phase: hand the DP the present-owner's client origin on the
 * panel (`set_present_origin`, panel-relative device px; (0,0) =
 * display-scoped) — the slot the Linux vendor DP honours, and the same value
 * the in-process vk_native compositor feeds (wl_geom's monitor-relative device
 * origin). Re-asserted every submit so a moved window keeps its phase; no-op
 * for a DP without the slot (sim_display).
 */
static void
weave_feed_dp_geometry(struct multi_compositor *mc)
{
	if (!MW(mc)->have_geometry || MW(mc)->dp == NULL) {
		return;
	}
	// One snapshot of the panel frame per submit: the value fed, the change
	// test and the log line all describe the same frame.
	const struct u_weave_panel_frame panel = weave_panel_frame(mc);
	const bool panel_moved = MW(mc)->have_panel_frame && !u_weave_panel_frame_equal(&MW(mc)->panel_frame, &panel);
	int32_t ox = 0, oy = 0;
	const enum u_weave_origin_source src = weave_panel_relative_origin_in(mc, &panel, &ox, &oy);
	const bool fed =
	    xrt_display_processor_vk_set_present_origin((struct xrt_display_processor_vk *)MW(mc)->dp, ox, oy);
	if (MW(mc)->geometry_dirty || panel_moved || !MW(mc)->have_panel_frame) {
		// The first resolve and a panel change are lifecycle events (WARN);
		// an origin-only change follows every step of a drag (INFO), as the
		// macOS engine does.
		const bool lifecycle = !MW(mc)->have_panel_frame || panel_moved;
		MW(mc)->geometry_dirty = false;
		MW(mc)->panel_frame = panel;
		MW(mc)->have_panel_frame = true;
		U_LOG_IFL(
		    (lifecycle ? U_LOGGING_WARN : U_LOGGING_INFO), u_log_get_global_level(),
		    "weave(#1699): present origin (%d,%d) panel-relative (from %s; window %d,%d, panel X11 origin "
		    "(%d,%d) %ux%u, device %ux%u @ %.4f) %s the DP phase slot%s",
		    ox, oy, u_weave_origin_source_str(src), MW(mc)->win_x, MW(mc)->win_y, panel.screen_left,
		    panel.screen_top, panel.desktop_w, panel.desktop_h, panel.native_w, panel.native_h, panel.scale,
		    fed ? "fed to" : "NOT accepted by (no set_present_origin slot — display-scoped weave)",
		    panel_moved ? " — the panel's desktop geometry changed under the bound window (live display-scale "
		                  "/ arrangement change, #2251)"
		                : "");
	}
}


#ifdef COMP_MULTI_WEAVE_HAVE_SEGMENTS
/*
 *
 * Per-screen display processors (#2218 item 6, ADR-047 D2 / Amendment 4 on
 * desktop Linux).
 *
 * A bound window that is not wholly on the system-default screen is woven per
 * screen, the rule the Windows service applies to the same present-owner
 * (#1884) and the in-process compositors apply to their own windows: each
 * screen's part (segment = window ∩ screen) by the display processor of THAT
 * screen — a windowless per-screen DP (create_dp_vk_for_screen) from the
 * screen's own registry claimant, so a per-screen preference (`dp use <id>
 * --screen <key>`) decides it — with that screen's present origin, scissored
 * into the one woven output; the default screen's part by this engine's own DP
 * (MW(mc)->dp), phased exactly as before. A segment no DP can weave (no
 * claimant, no per-screen factory, or a DP needing 1:1 pixels on a screen that
 * resamples the window) and the part of the window on no screen are painted
 * flat — the #1654 off-panel rule, now per screen. The manager is the
 * in-process Vulkan compositor's (comp_vk_native_segments): same table, same
 * DP lifecycle hysteresis, same crop-before-DP, same flat fill.
 *
 */

//! Destroy the manager (its DPs and crop images). Rare: a screen-table change
//! or teardown — waits the queue idle first (the manager's destroy contract).
static void
weave_segs_release(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (MW(mc)->segs != NULL) {
		weave_queue_wait_idle(vk);
		comp_vk_native_segments_destroy(&MW(mc)->segs);
	}
	MW(mc)->segs_split = false;
	MW(mc)->segs_logged_key = 0;
}

static void
weave_segs_free(struct vk_bundle *vk, struct multi_compositor *mc)
{
	weave_segs_release(vk, mc);
	free(MW(mc)->segs_list);
	free(MW(mc)->segs_info);
	free(MW(mc)->segs_proj);
	MW(mc)->segs_list = NULL;
	MW(mc)->segs_info = NULL;
	MW(mc)->segs_proj = NULL;
	MW(mc)->segs_generation = 0;
}

/*!
 * (Re)build the manager when the system's screen table moved (start-up, a
 * hotplug, a re-claim, a per-screen preference). Built once per generation,
 * successful or not, so a hopeless table is not retried every frame.
 *
 * @return true when the manager exists and segments (>= 2 placed screens and
 *         a registry entry for the system-default screen).
 */
static bool
weave_segs_sync(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (MW(mc)->segs_list == NULL) {
		MW(mc)->segs_list = U_TYPED_CALLOC(struct xrt_screen_list);
		MW(mc)->segs_info = U_TYPED_CALLOC(struct xrt_system_compositor_info);
		MW(mc)->segs_proj = U_TYPED_CALLOC(struct xrt_screen_list);
		MW(mc)->segs_frame = -1;
		if (MW(mc)->segs_list == NULL || MW(mc)->segs_info == NULL || MW(mc)->segs_proj == NULL) {
			weave_segs_free(vk, mc);
			return false;
		}
	}
	const uint64_t gen =
	    multi_system_weave_screens_snapshot(mc->msc, MW(mc)->segs_generation, MW(mc)->segs_list, MW(mc)->segs_info);
	if (gen == 0) {
		return false; // never handed a screen table: the single-DP weave
	}
	if (gen != MW(mc)->segs_generation) {
		weave_segs_release(vk, mc);
		MW(mc)->segs_generation = gen;
		memset(MW(mc)->segs_proj, 0, sizeof(*MW(mc)->segs_proj));
		struct comp_vk_native_segments *segs =
		    comp_vk_native_segments_create(vk, MW(mc)->cmd_pool, VK_NULL_HANDLE /* the DPs see main_queue */);
		if (segs != NULL) {
			comp_vk_native_segments_set_screens(segs, MW(mc)->segs_list, MW(mc)->segs_info, 0);
		}
		MW(mc)->segs = segs;
		const bool on = segs != NULL && comp_vk_native_segments_enabled(segs);
		// Lifecycle: once per screen-table generation, per present-owner.
		U_LOG_W("weave(#2218): present-owner screen table generation %llu (%u screen(s)) — %s",
		        (unsigned long long)gen, MW(mc)->segs_list->count,
		        on ? "a window not wholly on the default screen is woven by each screen's own DP"
		           : "per-screen weaving off (fewer than two placed screens, no registry entry for the "
		             "default screen, or DXR_SEGMENTS=0): single-DP weave");
	}
	return MW(mc)->segs != NULL && comp_vk_native_segments_enabled(MW(mc)->segs);
}

/*!
 * One WARN when what the weave does per screen changes — split or not, and
 * which screens — never per drag step (the geometry moves every frame of a
 * drag; the screens a window covers change at a human rate).
 */
static void
weave_segs_log(struct multi_compositor *mc, bool split)
{
	const struct comp_segment_table *t = comp_vk_native_segments_get_table(MW(mc)->segs);
	uint64_t key = split ? 1u : 0u;
	if (split && t != NULL) {
		key ^= (uint64_t)t->count << 1;
		for (uint32_t k = 0; k < t->count; k++) {
			key = key * 1099511628211ull ^ t->seg[k].screen_id;
		}
		key |= 1u;
	}
	if (key == MW(mc)->segs_logged_key) {
		return;
	}
	const bool was_split = (MW(mc)->segs_logged_key & 1u) != 0;
	MW(mc)->segs_logged_key = key;
	if (!split) {
		if (was_split) {
			U_LOG_W(
			    "weave(#2218): window %d,%d %ux%u is wholly on the default screen again — single-DP weave",
			    MW(mc)->win_x, MW(mc)->win_y, MW(mc)->win_w, MW(mc)->win_h);
		}
		return;
	}
	struct comp_weave_segment_owner own[COMP_SEGMENTS_MAX];
	const uint32_t n = comp_weave_screens_owners(t, MW(mc)->segs_list, own, COMP_SEGMENTS_MAX);
	char buf[768];
	size_t used = 0;
	buf[0] = '\0';
	for (uint32_t k = 0; k < n && used + 1 < sizeof(buf); k++) {
		const int w = snprintf(buf + used, sizeof(buf) - used,
		                       "%s[%u] screen 0x%016llx by '%s' (%s) canvas %d,%d %ux%u present origin %d,%d%s",
		                       k > 0 ? "; " : "", k, (unsigned long long)own[k].screen_id,
		                       own[k].plugin_id[0] != '\0' ? own[k].plugin_id : "(no claimant: flat 2D)",
		                       own[k].session_dp ? "the engine's own DP" : "a per-screen DP",
		                       own[k].window_rect.x, own[k].window_rect.y, own[k].window_rect.w,
		                       own[k].window_rect.h, own[k].present_origin_x, own[k].present_origin_y,
		                       own[k].one_to_one ? "" : " (resampled: flat unless the DP tolerates it)");
		if (w < 0) {
			break;
		}
		used += (size_t)w < sizeof(buf) - used ? (size_t)w : sizeof(buf) - used - 1;
	}
	U_LOG_W("weave(#2218): window %d,%d %ux%u woven per screen (%s frame) — %s", MW(mc)->win_x, MW(mc)->win_y,
	        MW(mc)->win_w, MW(mc)->win_h, comp_weave_frame_str((enum comp_weave_frame)MW(mc)->segs_frame), buf);
}

/*!
 * ADR-047 Amendment 10: publish what this submit decided for the session's
 * other readers (the IPC main loop, a locating session): the effective table
 * the window's apps are told and, when woven per screen, the per-screen table
 * with every screen's eyes as of now. Holding weave.mutex; pub_mutex is a leaf.
 */
static void
weave_publish(struct multi_compositor *mc,
              bool weaves,
              const struct xrt_effective_mode_table *eff,
              const struct xrt_segment_metrics *segs)
{
	if (!MW(mc)->pub_mutex_initialized) {
		return;
	}
	os_mutex_lock(&MW(mc)->pub_mutex);
	MW(mc)->pub_weaves = weaves;
	MW(mc)->pub_window_id = MW(mc)->window_id;
	if (eff != NULL) {
		MW(mc)->pub_eff = *eff;
	} else {
		U_ZERO(&MW(mc)->pub_eff);
	}
	if (segs != NULL) {
		MW(mc)->pub_segs = *segs;
	} else {
		U_ZERO(&MW(mc)->pub_segs);
	}
	os_mutex_unlock(&MW(mc)->pub_mutex);
}

/*!
 * One metric update of the per-screen weave: place the screens in the
 * window's frame (comp_weave_screens_project), hand a moved projection to the
 * manager without disturbing its DPs, follow the view size (ADR-047 Amendment
 * 10: every submit with a placed window, also the ones that cannot split, so
 * the size follows the window back), and - when @p may_split - recompute the
 * table and run the DP lifecycle (hysteresis: a DP is created after 2 updates
 * on its screen and retired ~30 updates after the window left it).
 *
 * Holding weave.mutex, the previous frame waited.
 *
 * @return true when this submit must be woven per screen.
 */
static bool
weave_segs_update(struct vk_bundle *vk, struct multi_compositor *mc, bool may_split)
{
	if (!weave_segs_sync(vk, mc)) {
		weave_publish(mc, MW(mc)->have_geometry, NULL, NULL);
		return false;
	}
	const struct comp_weave_window win = {
	    .x = MW(mc)->win_x,
	    .y = MW(mc)->win_y,
	    .w = MW(mc)->win_w,
	    .h = MW(mc)->win_h,
	    .logical_valid = MW(mc)->win_logical.valid,
	    .logical_x = MW(mc)->win_logical.x,
	    .logical_y = MW(mc)->win_logical.y,
	    .logical_scale = MW(mc)->win_logical.scale,
	};
	struct xrt_screen_list proj;
	struct comp_seg_rect wr;
	const enum comp_weave_frame frame = comp_weave_screens_project(MW(mc)->segs_list, &win, &proj, &wr);
	if ((int)frame != MW(mc)->segs_frame) {
		MW(mc)->segs_frame = (int)frame;
		// Human-rate: changes with the bind's shape (v12 logical origin or not).
		U_LOG_W("weave(#2218): window placed against the screens in the %s frame%s",
		        comp_weave_frame_str(frame),
		        frame == COMP_WEAVE_FRAME_NONE
		            ? " — no v12 logical origin on a scaled desktop: the device frame is ambiguous, single-DP "
		              "weave with the off-panel 2D rule"
		            : "");
	}
	if (frame == COMP_WEAVE_FRAME_NONE) {
		weave_publish(mc, true, NULL, NULL);
		return false;
	}
	if (comp_weave_screens_compare(MW(mc)->segs_proj, &proj) != COMP_WEAVE_SCREENS_SAME) {
		if (!comp_vk_native_segments_set_screen_geometry(MW(mc)->segs, &proj)) {
			weave_publish(mc, true, NULL, NULL);
			return false; // cannot happen (same list, same filter): stay single-DP
		}
		*MW(mc)->segs_proj = proj;
	}
	const struct comp_seg_rect canvas = {0, 0, wr.w, wr.h};

	// ADR-047 Amendment 10: the view size follows the window's screen. The
	// present-owner is never a legacy app; it lays its views out from what it
	// enumerates, so no view cap here (0) and the instance's worst case clamps.
	const struct xrt_system_compositor_info *info = &mc->msc->base.info;
	(void)comp_vk_native_segments_update_view_size(MW(mc)->segs, &wr, &canvas, MW(mc)->head_modes,
	                                               MW(mc)->head_mode_count, 0, info->atlas_width_pixels,
	                                               info->atlas_height_pixels);
	struct xrt_effective_mode_table eff;
	(void)comp_vk_native_segments_get_effective_table(MW(mc)->segs, &eff);

	bool split = false;
	if (may_split) {
		split = comp_vk_native_segments_update(MW(mc)->segs, &wr, &canvas, (int32_t)WEAVE_VK_FORMAT,
		                                       !MW(mc)->fence_pending, 0);
		// Every per-screen DP follows this session's confirmed 2D/3D state, like
		// the engine's own DP (a DP the update just created gets it here).
		comp_vk_native_segments_set_display_mode(MW(mc)->segs, !MW(mc)->hw_2d_confirmed);
		weave_segs_log(mc, split);
	}

	// The per-screen table with every screen's eyes NOW, for a locating
	// session whose element lies wholly on a non-primary screen (the
	// Amendment 4 addendum): that screen's own DP's eyes (nominal where it
	// does not track), never this engine's DP's (the session screen's camera).
	struct xrt_segment_metrics *segs = NULL;
	struct xrt_segment_metrics m;
	if (split && comp_vk_native_segments_get_metrics(MW(mc)->segs, &wr, &canvas, true, &m)) {
		for (uint32_t k = 0; k < m.count && k < XRT_MAX_SEGMENTS; k++) {
			struct xrt_segment_metric *g = &m.seg[k];
			if (g->is_primary) {
				g->have_eyes =
				    xrt_display_processor_get_predicted_eye_positions(MW(mc)->dp, &g->eyes) &&
				    g->eyes.valid;
			} else {
				g->have_eyes = comp_vk_native_segments_get_eyes(MW(mc)->segs, g->screen_id, &g->eyes);
			}
			if (!g->have_eyes) {
				U_ZERO(&g->eyes);
			}
		}
		segs = &m;
	}
	weave_publish(mc, true, &eff, segs);
	return split;
}
#endif // COMP_MULTI_WEAVE_HAVE_SEGMENTS

/*!
 * Which output kind to (re)allocate. A client's explicit request (an export of
 * the other kind) wins; otherwise the first submit's path decides — a dma-buf
 * submit gets a dma-buf output, a plain one keeps stage A's OPAQUE_FD. A device
 * without dma-buf export always gets OPAQUE_FD.
 */
static bool
weave_want_dmabuf_output(struct vk_bundle *vk, struct multi_compositor *mc, bool dmabuf_submit)
{
	if (MW(mc)->out_kind_req == 0) {
		MW(mc)->out_kind_req = dmabuf_submit ? 2 : 1;
	}
	return MW(mc)->out_kind_req == 2 && vk_dmabuf_supported(vk);
}

/*
 *
 * Off-panel 2D (#1654 on the service path).
 *
 */

/*!
 * DXR_SPAN_2D=0 (or the in-process name DXR_WAYLAND_SPAN_2D=0) turns the
 * off-panel 2D off: the whole output is then woven, which shows the interlace
 * on whatever monitor the rest of the window is on.
 */
static bool
weave_span_2d_enabled(void)
{
	static int enabled = -1;
	if (enabled < 0) {
		const char *e = getenv("DXR_SPAN_2D");
		if (e == NULL) {
			e = getenv("DXR_WAYLAND_SPAN_2D");
		}
		enabled = (e != NULL && e[0] == '0') ? 0 : 1;
	}
	return enabled == 1;
}

/*!
 * The part of the output that is NOT on the 3D panel, in OUTPUT pixels.
 *
 * The weave is only correct where the lens is. A present-owner window dragged
 * partly (or wholly) onto an ordinary monitor is still one output, so its
 * off-panel part would show the interlace as a double image; it gets flat 2D
 * instead, exactly as the in-process Vulkan compositor does
 * (vk_composite_offpanel_2d). Not a vendor concern: the DP weaves what it is
 * given, and deciding where the panel is is the runtime's job.
 *
 * Platform-neutral on purpose: the window rect is the caller-published
 * geometry (device px, desktop-absolute — Wayland or X11 alike), and the
 * panel rect is the one the present origin is computed against
 * (weave_feed_dp_geometry), so the bands and the weave phase never disagree.
 *
 * The bands come from u_wl_offpanel_bands (pure arithmetic, pinned by
 * tests_aux_wayland_geom) in window pixels and are mapped to the output by
 * u_wl_offpanel_bands_to_output (u_weave_span2d.h, tests_aux_weave_span2d):
 * 1:1 for the batch / legacy layouts (the output IS the window client area,
 * from its top-left), scaled by output/window for the v6 N-view layout (the
 * output is one content view, the window at viewScale).
 *
 * @return the band count; 0 = entirely on the panel (the common case), or no
 *         geometry, or turned off.
 */
static uint32_t
weave_offpanel_bands(struct multi_compositor *mc, bool nview, struct u_wl_rect_px out[4], bool *out_whole)
{
	*out_whole = false;
	if (!weave_span_2d_enabled() || !MW(mc)->have_geometry || MW(mc)->win_w == 0 || MW(mc)->win_h == 0 ||
	    MW(mc)->out_w == 0 || MW(mc)->out_h == 0) {
		return 0;
	}
	const struct xrt_system_compositor_info *info = &mc->msc->base.info;

	// Panel size: the DP's own answer when it has one (what vk_native uses),
	// else the plug-in's display info.
	uint32_t panel_w = 0, panel_h = 0;
	{
		int32_t ignored_left = 0, ignored_top = 0;
		if (MW(mc)->dp == NULL ||
		    !xrt_display_processor_get_display_pixel_info(MW(mc)->dp, &panel_w, &panel_h, &ignored_left,
		                                                  &ignored_top) ||
		    panel_w == 0 || panel_h == 0) {
			panel_w = info->display_pixel_width;
			panel_h = info->display_pixel_height;
		}
	}
	// DXR_TEST_SPAN_2D_INSET=N (test hook, off by default): pretend the panel
	// is N px narrower and shorter, so the band path is reachable without a
	// second monitor. Diagnostics only — it paints 2D over real panel pixels.
	{
		static long inset = -1;
		if (inset < 0) {
			const char *e = getenv("DXR_TEST_SPAN_2D_INSET");
			inset = e != NULL ? strtol(e, NULL, 10) : 0;
			if (inset < 0) {
				inset = 0;
			}
		}
		if (inset > 0 && panel_w > (uint32_t)inset && panel_h > (uint32_t)inset) {
			panel_w -= (uint32_t)inset;
			panel_h -= (uint32_t)inset;
		}
	}

	int32_t ox = 0, oy = 0;
	(void)weave_panel_relative_origin(mc, &ox, &oy);
	struct u_wl_rect_px win_bands[4];
	const uint32_t win_count =
	    u_wl_offpanel_bands(ox, oy, panel_w, panel_h, MW(mc)->win_w, MW(mc)->win_h, win_bands);

	// Window px -> output px (pure arithmetic, pinned by tests_aux_weave_span2d).
	bool whole = false;
	const uint32_t n = u_wl_offpanel_bands_to_output(win_bands, win_count, MW(mc)->win_w, MW(mc)->win_h,
	                                                 MW(mc)->out_w, MW(mc)->out_h, nview, out, &whole);

	// Log on a change of state only (band count, or "entirely off"), never per
	// frame and not per drag step.
	const uint32_t state = n | (whole ? 0x100u : 0u);
	if (state != MW(mc)->last_offpanel_band_count) {
		MW(mc)->last_offpanel_band_count = state;
		U_LOG_W(
		    "weave(#1699) SPAN_2D: window at (%d, %d) %ux%u panel-relative on a %ux%u panel — %u off-panel "
		    "band(s) painted flat 2D%s",
		    ox, oy, MW(mc)->win_w, MW(mc)->win_h, panel_w, panel_h, n,
		    whole ? " (entirely off the panel: weave skipped)" : "");
	}
	*out_whole = whole;
	return n;
}

/*
 *
 * Flat regions (spec v8, browser#88, on desktop Linux).
 *
 */

//! Wire caps (IPC_WEAVE_SUBMIT_FLAT_RECTS_MAX / _SET_SCREEN_FLAT_RECTS_MAX,
//! ipc_protocol.h — not included by the compositor).
#define WEAVE_SUBMIT_FLAT_MAX 16
#define WEAVE_SCREEN_FLAT_MAX 8
//! Per-submit + sticky flat rects; also bounds one paint call.
#define WEAVE_FLAT_MAX_RECTS (WEAVE_SUBMIT_FLAT_MAX + WEAVE_SCREEN_FLAT_MAX)
#define WEAVE_PAINT_MAX_RECTS WEAVE_FLAT_MAX_RECTS

/*!
 * DXR_WEAVE_FLAT_2D=0 turns the flat-region paint off: the flat lists are then
 * accepted and ignored, exactly as before (and as on macOS / Android).
 */
static bool
weave_flat_2d_enabled(void)
{
	static int enabled = -1;
	if (enabled < 0) {
		const char *e = getenv("DXR_WEAVE_FLAT_2D");
		enabled = (e != NULL && e[0] == '0') ? 0 : 1;
	}
	return enabled == 1;
}

/*!
 * The caller's flat regions in OUTPUT pixels: union of this submit's
 * window-relative @p flat_rects and the sticky screen-space latch
 * (comp_multi_weave_set_screen_flat_regions), clipped to the window.
 *
 * Why painted, not wished. On Windows these rects are subtracted from a
 * per-region hardware wish the DP turns into a local lens switch, and the
 * woven pixels are untouched. No desktop-Linux DP has a per-region lens: the
 * only vendor one (Leia, drv_leia_linux) takes the same publish_local_zone_mask
 * slot but reduces it to one global on/off (zone_grid 1x1). So a flat region
 * would stay woven — a browser popup over inline 3D shown through the
 * interlace, split into two "eyes" of page pixels. Instead the runtime paints
 * those rects flat, from the same source the pixels came from (the input page
 * for a batch submit; the flat view otherwise), exactly as the off-panel
 * bands are painted. The window geometry is needed for the sticky latch (it
 * is screen-absolute) and for the v6 scale; without it only the per-submit
 * rects apply, 1:1 on the output.
 *
 * @return the rect count (0 = nothing flat, the common case).
 */
static uint32_t
weave_flat_rects(struct multi_compositor *mc,
                 bool nview,
                 uint32_t flat_rect_count,
                 const struct xrt_rect *flat_rects,
                 struct u_wl_rect_px out[WEAVE_FLAT_MAX_RECTS])
{
	uint32_t n = 0;
	if (weave_flat_2d_enabled() && MW(mc)->out_w != 0 && MW(mc)->out_h != 0) {
		struct u_wl_rect_px win_rects[WEAVE_SUBMIT_FLAT_MAX];
		struct u_wl_rect_px scr_rects[WEAVE_SCREEN_FLAT_MAX];
		uint32_t win_count = 0, scr_count = 0;
		for (uint32_t i = 0; flat_rects != NULL && i < flat_rect_count && i < ARRAY_SIZE(win_rects); i++) {
			// xrt_offset names its fields w/h; they hold x/y here.
			win_rects[win_count++] = (struct u_wl_rect_px){flat_rects[i].offset.w, flat_rects[i].offset.h,
			                                               flat_rects[i].extent.w, flat_rects[i].extent.h};
		}
		const bool geo = MW(mc)->have_geometry && MW(mc)->win_w != 0 && MW(mc)->win_h != 0;
		for (uint32_t i = 0; geo && i < MW(mc)->screen_flat_rect_count && i < ARRAY_SIZE(scr_rects); i++) {
			const struct xrt_rect *r = &MW(mc)->screen_flat_rects[i];
			scr_rects[scr_count++] =
			    (struct u_wl_rect_px){r->offset.w, r->offset.h, r->extent.w, r->extent.h};
		}
		const uint32_t win_w = geo ? MW(mc)->win_w : MW(mc)->out_w;
		const uint32_t win_h = geo ? MW(mc)->win_h : MW(mc)->out_h;
		n = u_wl_flat_rects_to_output(win_rects, win_count, scr_rects, scr_count, MW(mc)->win_x, MW(mc)->win_y,
		                              win_w, win_h, MW(mc)->out_w, MW(mc)->out_h, nview && geo, out,
		                              WEAVE_FLAT_MAX_RECTS);
	}

	// Log on a change of the painted count only, never per frame.
	if (n != MW(mc)->last_flat_count) {
		MW(mc)->last_flat_count = n;
		U_LOG_W("weave(#1699) FLAT_2D: %u flat region(s) painted flat in the %ux%u output (%u sticky latched)",
		        n, MW(mc)->out_w, MW(mc)->out_h, MW(mc)->screen_flat_rect_count);
	}
	return n;
}

//! One-time init of the premul-over pipeline (shared by the overlay and the
//! off-panel bands) and ONE descriptor-pool reset per frame (the pool must not
//! be reset between two draws recorded into the same frame).
static bool
weave_blend_begin(struct vk_bundle *vk, struct multi_compositor *mc, bool *begun)
{
	if (!MW(mc)->overlay_blend_initialized) {
		MW(mc)->overlay_blend_initialized =
		    vk_local2d_composite_init(&MW(mc)->overlay_blend, vk, WEAVE_VK_FORMAT, WEAVE_VK_FORMAT);
		if (MW(mc)->overlay_blend_initialized) {
			U_LOG_W("weave(#1699): premul-over blend pipeline ready");
		} else {
			U_LOG_E("weave(#1699): premul-over blend init failed");
			return false;
		}
	}
	if (!*begun) {
		vk_local2d_composite_begin_frame(&MW(mc)->overlay_blend, vk);
		*begun = true;
	}
	return true;
}

/*!
 * Paint each rect of the output (an off-panel band, or a flat region — see
 * weave_flat_rects) with flat 2D copied from @p src_view at the rect's own
 * output coordinates offset by (@p tile_x, @p tile_y). For an off-panel band
 * the source is one view of the
 * pre-weave atlas the DP consumed — the centre tile, which for a stereo pair
 * is the left eye. That tile is output-sized and in register with the window
 * on every layout (batch: the SBS scratch's left tile, i.e. each rect's left
 * half unsqueezed at the rect's own position; v6: one content view), so a band
 * samples it 1:1 at its own output coordinates.
 *
 * The band is cleared to transparent first and the tile drawn premul-over onto
 * that, i.e. a copy — outside the rects the scratch is transparent, exactly as
 * the weave's output is there. Output in COLOR_ATTACHMENT_OPTIMAL on entry and
 * exit; @p src_view in SHADER_READ_ONLY_OPTIMAL.
 */
static void
weave_paint_offpanel(struct vk_bundle *vk,
                     struct multi_compositor *mc,
                     VkCommandBuffer cmd,
                     const struct u_wl_rect_px *bands,
                     uint32_t band_count,
                     VkImageView src_view,
                     uint32_t src_w,
                     uint32_t src_h,
                     uint32_t tile_x,
                     uint32_t tile_y,
                     bool *blend_begun)
{
	if (band_count == 0 || src_view == VK_NULL_HANDLE || src_w == 0 || src_h == 0 ||
	    !weave_blend_begin(vk, mc, blend_begun)) {
		return;
	}

	// Order after the weave's writes (or the UNDEFINED transition when the
	// weave was skipped).
	weave_layout_barrier(vk, cmd, MW(mc)->out_image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                     VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

	// Clear the bands inside a render pass: vkCmdClearAttachments needs no
	// transfer usage or format feature on the (possibly DRM-modifier) output.
	VkRenderPassBeginInfo rp_bi = {
	    .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
	    .renderPass = MW(mc)->render_pass,
	    .framebuffer = MW(mc)->out_fb,
	    .renderArea = {{0, 0}, {MW(mc)->out_w, MW(mc)->out_h}},
	};
	vk->vkCmdBeginRenderPass(cmd, &rp_bi, VK_SUBPASS_CONTENTS_INLINE);
	VkClearAttachment clear = {
	    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
	    .colorAttachment = 0,
	    .clearValue = {.color = {.float32 = {0.0f, 0.0f, 0.0f, 0.0f}}},
	};
	VkClearRect clear_rects[WEAVE_PAINT_MAX_RECTS];
	if (band_count > WEAVE_PAINT_MAX_RECTS) {
		band_count = WEAVE_PAINT_MAX_RECTS;
	}
	for (uint32_t i = 0; i < band_count; i++) {
		clear_rects[i] = (VkClearRect){
		    .rect = {{bands[i].x, bands[i].y}, {(uint32_t)bands[i].w, (uint32_t)bands[i].h}},
		    .baseArrayLayer = 0,
		    .layerCount = 1,
		};
	}
	vk->vkCmdClearAttachments(cmd, 1, &clear, band_count, clear_rects);
	vk->vkCmdEndRenderPass(cmd);

	weave_layout_barrier(vk, cmd, MW(mc)->out_image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
	                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                     VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
	                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

	for (uint32_t i = 0; i < band_count; i++) {
		const struct u_wl_rect_px r = bands[i];
		vk_local2d_composite_flatten_draw(&MW(mc)->overlay_blend, vk, cmd, MW(mc)->out_fb, MW(mc)->out_w,
		                                  MW(mc)->out_h, src_view, r.x, r.y, (uint32_t)r.w, (uint32_t)r.h,
		                                  (float)(tile_x + (uint32_t)r.x) / (float)src_w,
		                                  (float)(tile_y + (uint32_t)r.y) / (float)src_h,
		                                  (float)r.w / (float)src_w, (float)r.h / (float)src_h,
		                                  /*unpremultiplied*/ false);
	}
}

/*!
 * Record, submit and complete ONE weave of @p in (+ @p ov) into the output —
 * shared by the stage-A plain-handle submit and the stage-B dma-buf submit,
 * which differ only in how the slots were imported (their queue family says
 * which ownership barriers to record), whether an acquire semaphore is waited,
 * and whether completion is a release sync_file or a synchronous wait.
 *
 * Called with the engine lock held, after weave_wait_prev_frame succeeded.
 * *out_release_fd is written only on the asynchronous path.
 */
/*
 *
 * XR_DXR_lift §6: lifted weave rects (vk_conv_weave through comp_multi_weave_lift).
 *
 */

//! This submit's lifted rects (taken at the top of the submit: valid for exactly one).
/*!
 * How far a weave tile's edge pixels reach into the SBS atlas around the tile when a 2D layer
 * is composited in the weave (displayxr-runtime #2546, the D3D11 batch weave's
 * WEAVE_TILE_EDGE_UNDERLAY_PX). The DP's 2D lens filter reaches about half a lens period plus
 * half the slant over a colour cycle plus ~2 px past a hole edge, one more period and cycle while
 * the layer changes (LeiaSR sr_dx11.h): a few pixels on current panels. Anything wider only costs
 * fill, because the opaque page covers it.
 */
#define WEAVE_TILE_EDGE_UNDERLAY_PX 16

/*!
 * One edge strip: a one-texel-wide column or row of an eye's source, replicated (NEAREST) over a
 * margin of its atlas tile.
 */
struct weave_edge_blit
{
	VkImage src;
	VkImageLayout src_layout;
	VkImageBlit blit;
};

/*!
 * Append the four edge strips of one eye's tile (ADR-027 hole-edge contract; the Linux port of
 * #2546's weave_extend_tile_edges).
 *
 * The page layer has an alpha-0 hole where the tile is, and a DP that band-limits that layer for
 * its lens softens the hole's edge, so coverage falls below 1 just OUTSIDE the tile. The DP blends
 * layer + (1 - coverage) * woven there; without this the woven side is the scratch's cleared
 * (0,0,0,0) and every windowed tile gets a dark line around it, at any page colour, scaling with
 * the filter strength. With the tile's own edge colour underneath the blend stays continuous;
 * everywhere the page is opaque the margin is covered and never seen.
 *
 * Recorded before ANY tile is stretched, so a neighbouring tile overwrites the margin. Corners
 * come from the left and right strips, stretched over the extra rows. Each strip is clamped to the
 * eye's own tile [tile_x, tile_x + tile_w) x [0, tile_h): the scratch holds both eyes side by side.
 *
 * @param sx,sy,sw,sh The eye's pixels in @p src (its staged copy: 0,0,w,h; or the input half-rect).
 * @param tile_x      Where this eye's tile starts in the scratch (0, or out_w).
 * @param rx,ry,rw,rh The rect in window pixels, as the tile itself is stretched.
 */
static uint32_t
weave_edge_blits_append(struct weave_edge_blit *out,
                        VkImage src,
                        VkImageLayout src_layout,
                        int32_t sx,
                        int32_t sy,
                        int32_t sw,
                        int32_t sh,
                        int32_t tile_x,
                        int32_t tile_w,
                        int32_t tile_h,
                        int32_t rx,
                        int32_t ry,
                        int32_t rw,
                        int32_t rh)
{
	const VkImageSubresourceLayers color_layer = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1};
	const int32_t m = WEAVE_TILE_EDGE_UNDERLAY_PX;
	const int32_t left = rx - m > 0 ? rx - m : 0;
	const int32_t right = rx + rw + m < tile_w ? rx + rw + m : tile_w;
	const int32_t top = ry - m > 0 ? ry - m : 0;
	const int32_t bottom = ry + rh + m < tile_h ? ry + rh + m : tile_h;
	uint32_t n = 0;

	// {source x0, y0, x1, y1}, {dest x0, y0, x1, y1} (dest in window pixels, before + tile_x).
	const int32_t strips[4][8] = {
	    {sx, sy, sx + 1, sy + sh, left, top, rx, bottom},                          // left column
	    {sx + sw - 1, sy, sx + sw, sy + sh, rx + rw, top, right, bottom},          // right column
	    {sx, sy, sx + sw, sy + 1, rx, top, rx + rw, ry},                           // top row
	    {sx, sy + sh - 1, sx + sw, sy + sh, rx, ry + rh, rx + rw, bottom},         // bottom row
	};
	for (uint32_t k = 0; k < 4; k++) {
		const int32_t *q = strips[k];
		if (q[6] <= q[4] || q[7] <= q[5]) {
			continue; // The rect touches the tile's edge on this side: no margin.
		}
		out[n++] = (struct weave_edge_blit){
		    .src = src,
		    .src_layout = src_layout,
		    .blit =
		        {
		            .srcSubresource = color_layer,
		            .srcOffsets = {{q[0], q[1], 0}, {q[2], q[3], 1}},
		            .dstSubresource = color_layer,
		            .dstOffsets = {{tile_x + q[4], q[5], 0}, {tile_x + q[6], q[7], 1}},
		        },
		};
	}
	return n;
}

struct weave_lift_set
{
	uint32_t count;
	uint64_t owner;
	struct xrt_lift_weave_rect rects[XRT_LIFT_WEAVE_RECTS_MAX];
};

static const struct xrt_lift_weave_rect *
weave_lift_binding(const struct weave_lift_set *lift, uint32_t rect_index)
{
	for (uint32_t k = 0; k < lift->count; k++) {
		if (lift->rects[k].rect_index == rect_index) {
			return &lift->rects[k];
		}
	}
	return NULL;
}

//! The window size the caller's rects are in (the bound geometry, else @p fb_w x @p fb_h).
static void
weave_lift_window(struct multi_compositor *mc, uint32_t fb_w, uint32_t fb_h, uint32_t *out_w, uint32_t *out_h)
{
	const bool geo = MW(mc)->have_geometry && MW(mc)->win_w != 0 && MW(mc)->win_h != 0;
	*out_w = geo ? MW(mc)->win_w : fb_w;
	*out_h = geo ? MW(mc)->win_h : fb_h;
}

/*!
 * Batch layout: each lifted rect's 2D frame (the WHOLE rect of the input,
 * GENERAL) is snapshotted into its stream, and the stream's latest pair -- or
 * the 2D frame, flat -- lands in both tiles of the SBS scratch
 * (TRANSFER_DST_OPTIMAL).
 */
static void
weave_lift_record_batch(struct multi_compositor *mc,
                        VkCommandBuffer cmd,
                        const struct comp_multi_weave_linux_slot *in,
                        uint32_t rect_count,
                        const struct xrt_rect *rects,
                        const struct weave_lift_set *lift)
{
	uint32_t win_w = 0, win_h = 0;
	weave_lift_window(mc, MW(mc)->out_w, MW(mc)->out_h, &win_w, &win_h);
	for (uint32_t k = 0; k < lift->count; k++) {
		const struct xrt_lift_weave_rect *b = &lift->rects[k];
		if (b->rect_index >= rect_count) {
			continue;
		}
		const struct xrt_rect *rr = &rects[b->rect_index];
		if (rr->extent.w <= 0 || rr->extent.h <= 0) {
			continue;
		}
		struct vk_conv_weave_rect r;
		memset(&r, 0, sizeof(r));
		r.binding = b;
		r.owner = lift->owner;
		r.src = (struct vk_conv_weave_image){in->image, VK_IMAGE_LAYOUT_GENERAL, in->format, in->w, in->h};
		r.x = rr->offset.w; // xrt_offset fields are named w/h
		r.y = rr->offset.h;
		r.w = (uint32_t)rr->extent.w;
		r.h = (uint32_t)rr->extent.h;
		r.dst = (struct vk_conv_weave_image){MW(mc)->sbs_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                                     WEAVE_VK_FORMAT, MW(mc)->sbs_w, MW(mc)->sbs_h};
		r.views = 2;
		r.tile_columns = 2;
		r.tile_w = MW(mc)->out_w;
		r.tile_h = MW(mc)->out_h;
		r.batch = true;
		comp_multi_weave_lift_rect_frame(mc, rr, win_w, win_h, (uint64_t)(uintptr_t)MW(mc)->dp, &r.frame);
		(void)comp_multi_weave_lift_record(&MW(mc)->lift, cmd, &r);
	}
}

/*!
 * v6 layout: tile 0's copy of each lifted rect (the crop, GENERAL) is
 * snapshotted and view v of the stream's latest result overwrites the rect in
 * tile v; until the first result the caller's flat tiles stay as drawn.
 */
static void
weave_lift_record_nview(struct multi_compositor *mc,
                        VkCommandBuffer cmd,
                        const struct xrt_weave_atlas_layout *layout,
                        uint32_t rect_count,
                        const struct xrt_rect *rects,
                        const struct weave_lift_set *lift)
{
	const uint32_t cvw = layout->content_view_w, cvh = layout->content_view_h;
	uint32_t win_w = 0, win_h = 0;
	weave_lift_window(mc, cvw, cvh, &win_w, &win_h);
	const float sx = (float)cvw / (float)win_w, sy = (float)cvh / (float)win_h;
	for (uint32_t k = 0; k < lift->count; k++) {
		const struct xrt_lift_weave_rect *b = &lift->rects[k];
		if (b->rect_index >= rect_count) {
			continue;
		}
		const struct xrt_rect *rr = &rects[b->rect_index];
		// Tile-0 region, clipped to tile 0.
		float fx0 = (float)rr->offset.w * sx, fy0 = (float)rr->offset.h * sy;
		float fx1 = fx0 + (float)rr->extent.w * sx, fy1 = fy0 + (float)rr->extent.h * sy;
		fx0 = fx0 < 0.0f ? 0.0f : fx0;
		fy0 = fy0 < 0.0f ? 0.0f : fy0;
		fx1 = fx1 > (float)cvw ? (float)cvw : fx1;
		fy1 = fy1 > (float)cvh ? (float)cvh : fy1;
		if (fx1 - fx0 < 1.0f || fy1 - fy0 < 1.0f) {
			continue;
		}
		struct vk_conv_weave_rect r;
		memset(&r, 0, sizeof(r));
		r.binding = b;
		r.owner = lift->owner;
		r.src = (struct vk_conv_weave_image){MW(mc)->crop_image, VK_IMAGE_LAYOUT_GENERAL, WEAVE_VK_FORMAT,
		                                     MW(mc)->crop_w, MW(mc)->crop_h};
		r.x = (int32_t)fx0;
		r.y = (int32_t)fy0;
		r.w = (uint32_t)(fx1 - fx0);
		r.h = (uint32_t)(fy1 - fy0);
		r.dst = r.src;
		r.views = layout->view_count;
		r.tile_columns = layout->tile_columns;
		r.tile_w = cvw;
		r.tile_h = cvh;
		r.batch = false;
		comp_multi_weave_lift_rect_frame(mc, rr, win_w, win_h, (uint64_t)(uintptr_t)MW(mc)->dp, &r.frame);
		(void)comp_multi_weave_lift_record(&MW(mc)->lift, cmd, &r);
	}
}

/*
 *
 * XR_DXR_cursor_depth v10 (ADR-046 Amendment 6): the weave-rect cursor.
 *
 * The Linux twin of the D3D11 service's svc_weave_cursor_draw. The policy, the
 * sprite bookkeeping and the per-view boxes are comp_multi_weave_cursor.c's
 * (shared with macOS); the pass is comp_multi_weave_cursor_vk.c's. What is
 * Linux here:
 *
 *  - THE POINTER. Windows reads it inside the submit (GetCursorPos). On
 *    Wayland a client - and the service is one - is never told where the
 *    pointer is outside its own surfaces, so there is nothing to read: the
 *    caller is the pointer source, through each entry's sampleUV, on every
 *    submit (spec v10). On an X11 session the service does read it
 *    (XQueryPointer on the root, through a dlopen()ed libX11 - no link-time
 *    dependency), in root pixels, against the bound geometry. An XWayland
 *    client of a Wayland session takes the caller path: XQueryPointer only
 *    follows the pointer over X11 surfaces there, and its root pixels are not
 *    the device pixels of a scaled desktop. DXR_WEAVE_CURSOR_POINTER=caller|os
 *    overrides (the probes script the pointer through `caller`).
 *  - THE TEXTURE CARRIER. An fd, imported with the engine's own importers
 *    (the ones the input and the overlay use) and copied into the pass's
 *    sprite image on the GPU, between the producer-family acquire and release
 *    the engine already does for every caller buffer.
 *
 */

//! dlsym() into a function pointer without ISO C's object-to-function cast (the
//! os_display_*_linux.c pattern).
#define WEAVE_DLSYM(lib, fn, name) (*(void **)(&(fn)) = dlsym((lib), (name)))

//! The X11 pointer reader: one connection per service process, opened on first use.
static struct
{
	pthread_mutex_t lock;
	bool tried;
	void *lib;
	void *dpy;
	unsigned long root;
	int (*query_pointer)(
	    void *, unsigned long, unsigned long *, unsigned long *, int *, int *, int *, int *, unsigned int *);
} g_weave_x11 = {.lock = PTHREAD_MUTEX_INITIALIZER};

//! Is this an X11 session (not XWayland under a Wayland one)?
static bool
weave_cursor_session_is_x11(void)
{
	const char *type = getenv("XDG_SESSION_TYPE");
	if (type != NULL && type[0] != '\0') {
		return strcmp(type, "x11") == 0;
	}
	const char *wl = getenv("WAYLAND_DISPLAY");
	const char *x = getenv("DISPLAY");
	return (wl == NULL || wl[0] == '\0') && x != NULL && x[0] != '\0';
}

/*!
 * The pointer in X root pixels. False when this is not an X11 session, libX11
 * or the display cannot be opened, or the pointer is on another X screen.
 */
static bool
weave_cursor_x11_pointer(int *out_x, int *out_y)
{
	bool ok = false;
	pthread_mutex_lock(&g_weave_x11.lock);
	if (!g_weave_x11.tried) {
		g_weave_x11.tried = true;
		if (weave_cursor_session_is_x11()) {
			// XOpenDisplay touches Xlib's process-global state, which no
			// XInitThreads guards here: take the runtime's Xlib lock against
			// the display hotplug sweep's own connections (os_xlib_lock.h).
			// The per-submit XQueryPointer below is a core request on this
			// private connection only, so g_weave_x11.lock is enough for it.
			os_xlib_lock();
			void *lib = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
			void *(*open_display)(const char *) = NULL;
			unsigned long (*default_root)(void *) = NULL;
			if (lib != NULL) {
				WEAVE_DLSYM(lib, open_display, "XOpenDisplay");
				WEAVE_DLSYM(lib, default_root, "XDefaultRootWindow");
				WEAVE_DLSYM(lib, g_weave_x11.query_pointer, "XQueryPointer");
			}
			void *dpy = (open_display != NULL && default_root != NULL && g_weave_x11.query_pointer != NULL)
			                ? open_display(NULL)
			                : NULL;
			if (dpy != NULL) {
				g_weave_x11.lib = lib;
				g_weave_x11.dpy = dpy;
				g_weave_x11.root = default_root(dpy);
			} else {
				g_weave_x11.query_pointer = NULL;
				if (lib != NULL) {
					dlclose(lib);
				}
			}
			os_xlib_unlock();
		}
		U_LOG_W("[weave cursor] pointer source: %s (ADR-046 Amendment 6)",
		        g_weave_x11.dpy != NULL
		            ? "the X server (XQueryPointer on the root, read inside the submit)"
		            : "the weave caller's sampleUV (no X11 session to read the pointer from: on Wayland a "
		              "service cannot)");
	}
	if (g_weave_x11.dpy != NULL) {
		unsigned long root = 0, child = 0;
		int rx = 0, ry = 0, wx = 0, wy = 0;
		unsigned int mask = 0;
		if (g_weave_x11.query_pointer(g_weave_x11.dpy, g_weave_x11.root, &root, &child, &rx, &ry, &wx, &wy,
		                              &mask) != 0) {
			*out_x = rx;
			*out_y = ry;
			ok = true;
		}
	}
	pthread_mutex_unlock(&g_weave_x11.lock);
	return ok;
}

//! Close a parked carrier fd.
static void
weave_cursor_drop_parked(struct multi_compositor *mc)
{
	if (MW(mc)->cursor_tex_pending) {
		weave_close_fd(&MW(mc)->cursor_tex_fd);
		MW(mc)->cursor_tex_pending = false;
	}
}

/*!
 * Import the parked texture carrier (the previous frame's GPU work was waited,
 * so the previous import may go). On failure the staged carrier is forgotten:
 * the cursor keeps its last look, or the default one.
 */
static void
weave_cursor_import_parked(struct vk_bundle *vk, struct multi_compositor *mc)
{
	if (!MW(mc)->cursor_tex_pending) {
		return;
	}
	weave_slot_release(vk, &MW(mc)->cursor_slot);
	struct comp_multi_weave_linux_slot *slot = &MW(mc)->cursor_slot;
	const int fd = MW(mc)->cursor_tex_fd;
	bool ok = false;
	if (MW(mc)->cursor_tex_is_dmabuf) {
		struct xrt_weave_dmabuf_desc desc = MW(mc)->cursor_tex_desc;
		desc.fd = fd;
		ok = vk_dmabuf_supported(vk) && weave_import_dmabuf(vk, mc, &desc, &slot->image, &slot->memory,
		                                                    &slot->view, &slot->format, "cursor sprite");
		slot->ext_queue_family = VK_QUEUE_FAMILY_FOREIGN_EXT;
		slot->w = desc.width;
		slot->h = desc.height;
	} else {
		struct stat st;
		ok = fstat(fd, &st) == 0 &&
		     weave_import_opaque_fd(vk, mc, fd, (uint64_t)st.st_dev, (uint64_t)st.st_ino, MW(mc)->cursor_tex_w,
		                            MW(mc)->cursor_tex_h, &slot->image, &slot->memory, &slot->view,
		                            "cursor sprite");
		slot->format = WEAVE_VK_FORMAT;
		slot->ext_queue_family = VK_QUEUE_FAMILY_EXTERNAL;
		slot->w = MW(mc)->cursor_tex_w;
		slot->h = MW(mc)->cursor_tex_h;
	}
	weave_cursor_drop_parked(mc); // the import took its own dup()
	if (!ok) {
		U_ZERO(slot);
		comp_multi_weave_cursor_drop_staged(&MW(mc)->cursor);
		U_LOG_W("[weave cursor] the caller's sprite texture could not be imported - keeping the last look");
		return;
	}
	slot->used = true;
	slot->first_use = true;
}

/*!
 * This submit's cursor: consume the request, and if there is one resolve the
 * frame and plan the draw. Returns true when the submit carries a request (it
 * then never samples the v6 input in place); @p out_draw.quad_count > 0 when
 * something is to be drawn.
 */
static bool
weave_cursor_begin(struct vk_bundle *vk,
                   struct multi_compositor *mc,
                   uint32_t rect_count,
                   const struct xrt_rect *rects,
                   const struct xrt_weave_atlas_layout *layout,
                   uint32_t fb_w,
                   uint32_t fb_h,
                   const struct weave_lift_set *lift,
                   struct comp_multi_weave_cursor_draw *out_draw)
{
	U_ZERO(out_draw);
	const uint64_t now_ns = os_monotonic_get_ns();
	struct xrt_weave_cursor_request req;
	bool released = false;
	if (!comp_multi_weave_cursor_begin(&MW(mc)->cursor, now_ns, &req, &released)) {
		if (released) {
			// No request for 1 s: the GPU copies go too (the previous frame was waited).
			weave_cursor_drop_parked(mc);
			weave_slot_release(vk, &MW(mc)->cursor_slot);
			comp_multi_weave_cursor_vk_release_sprite(&MW(mc)->cursor_vk, vk);
		}
		return false;
	}
	weave_cursor_import_parked(vk, mc);

	const struct xrt_system_compositor_info *info = &mc->msc->base.info;
	struct comp_multi_weave_cursor_frame f;
	U_ZERO(&f);
	f.client = MW(mc)->capture.tag;
	f.rects = rect_count > 0 ? rects : NULL;
	f.rect_count = rect_count;
	f.now_ns = now_ns;
	f.flat_2d = MW(mc)->hw_2d_confirmed;
	weave_lift_window(mc, fb_w, fb_h, &f.win_w, &f.win_h);
	const bool nview = layout != NULL && layout->view_count > 0;
	if (nview) {
		(void)u_cursor_weave_tiles_nview(layout->tile_columns, layout->content_view_w, layout->content_view_h,
		                                 f.win_w, f.win_h, &f.tiles);
		f.view_count = layout->view_count;
	} else {
		// Batch: the input IS the window, two tiles of it side by side.
		f.win_w = fb_w;
		f.win_h = fb_h;
		u_cursor_weave_tiles_batch(fb_w, fb_h, &f.tiles);
		f.view_count = 2;
	}
	for (uint32_t k = 0; lift != NULL && k < lift->count; k++) {
		if (lift->rects[k].depth_cursor && lift->rects[k].rect_index < 32) {
			f.lift_rect_mask |= 1u << lift->rects[k].rect_index;
		}
	}

	// The weave frame: the window's centre on the panel, display axes, metres.
	if (info->display_pixel_width > 0 && info->display_width_m > 0.0f) {
		f.m_per_px = info->display_width_m / (float)info->display_pixel_width;
		f.width_m = (float)f.win_w * f.m_per_px;
		f.height_m = (float)f.win_h * f.m_per_px;
		f.frame_valid = true;
		int32_t ox = 0, oy = 0;
		if (MW(mc)->have_geometry && info->display_pixel_height > 0) {
			(void)weave_panel_relative_origin(mc, &ox, &oy);
			// +x right in both frames; y negated: screen pixels run down.
			f.center[0] =
			    ((float)ox + (float)f.win_w * 0.5f - (float)info->display_pixel_width * 0.5f) * f.m_per_px;
			f.center[1] = -(((float)oy + (float)f.win_h * 0.5f - (float)info->display_pixel_height * 0.5f) *
			                f.m_per_px);
		}
	}
	// The default look's raster scale: the window's own scale when the caller
	// reported one, else the desktop's.
	f.backing_scale = MW(mc)->win_logical.valid && MW(mc)->win_logical.scale > 0.0f
	                      ? MW(mc)->win_logical.scale
	                      : (float)info->display_desktop_scale;

	// The pointer (see the block comment above).
	int rx = 0, ry = 0;
	const bool x11 = MW(mc)->have_geometry && weave_cursor_x11_pointer(&rx, &ry);
	if (comp_multi_weave_cursor_pointer_is_caller(x11)) {
		f.pointer = COMP_MULTI_WEAVE_CURSOR_POINTER_CALLER;
	} else {
		f.pointer = COMP_MULTI_WEAVE_CURSOR_POINTER_OS;
		f.os_pointer_read = x11;
		f.os_x = (float)(rx - MW(mc)->win_x) + 0.5f;
		f.os_y = (float)(ry - MW(mc)->win_y) + 0.5f;
		f.os_pointer_over_window =
		    x11 && f.os_x >= 0.0f && f.os_y >= 0.0f && f.os_x < (float)f.win_w && f.os_y < (float)f.win_h;
	}

	struct xrt_eye_positions eyes;
	U_ZERO(&eyes);
	if (xrt_display_processor_get_predicted_eye_positions(MW(mc)->dp, &eyes)) {
		f.eyes = &eyes;
	}
	(void)comp_multi_weave_cursor_plan(&MW(mc)->cursor, &req, &f, out_draw);
	return true;
}

/*!
 * Record the planned cursor into the atlas the DP is about to sample
 * (@p image in SHADER_READ_ONLY_OPTIMAL, on entry and exit).
 */
static void
weave_cursor_record(struct vk_bundle *vk,
                    struct multi_compositor *mc,
                    VkCommandBuffer cmd,
                    const struct comp_multi_weave_cursor_draw *draw,
                    VkImage image,
                    VkImageView view,
                    uint32_t w,
                    uint32_t h)
{
	struct comp_multi_weave_linux_slot *slot = &MW(mc)->cursor_slot;
	// The caller's carrier is taken from its producer only for the frame that
	// copies it into the sprite image.
	const bool copy = draw->rgba == NULL && slot->used && slot->image != VK_NULL_HANDLE &&
	                  comp_multi_weave_cursor_vk_needs_pixels(&MW(mc)->cursor_vk, draw);
	struct comp_multi_weave_cursor_vk_source src = {.image = slot->image, .w = slot->w, .h = slot->h};
	if (copy) {
		weave_acquire_slot(vk, cmd, slot, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
		slot->first_use = false;
	}
	const bool drawn = comp_multi_weave_cursor_vk_draw(
	    &MW(mc)->cursor_vk, vk, cmd, draw, copy ? &src : NULL, image, view, WEAVE_VK_FORMAT, w, h,
	    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	if (copy) {
		weave_release_slot(vk, cmd, slot, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT);
	}
	if (!drawn) {
		comp_multi_weave_cursor_not_drawn(&MW(mc)->cursor, MW(mc)->capture.tag,
		                                  "the Vulkan pass recorded nothing");
	}
}

/*
 *
 * Present feedback (XR_DXR_weave v21-v23) — #206 on the desktop-Linux
 * present-owner route.
 *
 * The caller (the browser) presents the woven output itself, so only it sees
 * when a frame reaches the screen. It reports "the frame you returned
 * fenceValue F for was first shown at T" (CLOCK_MONOTONIC ns, the first-pixel
 * / flip time: wp_presentation `presented`, VK_EXT_present_timing
 * IMAGE_FIRST_PIXEL_OUT — not a CPU wake time). comp_weave_pf pairs F with the
 * weave start stamped right before process_atlas, and every weave publishes the
 * vsync it is predicted to hit to the DP's set_predicted_scanout slot. The
 * Android engine's route, with the Windows service's knobs.
 *
 */

//! Same bound, for the same reason, as the other engines' publish sites.
#define WEAVE_PF_HORIZON_MAX_NS (200ULL * 1000ULL * 1000ULL)
//! Period of the summary lines.
#define WEAVE_PF_LOG_PERIOD_NS (5ULL * 1000ULL * 1000ULL * 1000ULL)

//! DXR_WEAVE_PRESENT_FEEDBACK=0 (the service's environment) ignores the reports.
static bool
weave_pf_enabled(void)
{
	static int cached = -1; // benign race: every reader computes the same value
	if (cached < 0) {
		const char *e = getenv("DXR_WEAVE_PRESENT_FEEDBACK");
		cached = (e != NULL && e[0] == '0') ? 0 : 1;
		if (cached == 0) {
			U_LOG_W(
			    "#206: weave present feedback IGNORED (DXR_WEAVE_PRESENT_FEEDBACK=0): the DP keeps its "
			    "own default horizon and submits return no display time");
		}
	}
	return cached != 0;
}

//! Published predictor: grid unless DXR_WEAVE_PF_QUEUE=1 (queue) or
//! DXR_WEAVE_PF_GRID=0 (median), as on Windows. All three are scored either way.
static enum comp_weave_pf_mode
weave_pf_mode(void)
{
	static int cached = -1;
	if (cached < 0) {
		const enum comp_weave_pf_mode m =
		    comp_weave_pf_mode_from_env(getenv("DXR_WEAVE_PF_QUEUE"), getenv("DXR_WEAVE_PF_GRID"));
		cached = (int)m;
		U_LOG_W(
		    "#206: weave present feedback publishes the %s predictor (DXR_WEAVE_PF_QUEUE=1 queue, "
		    "DXR_WEAVE_PF_GRID=0 median); all three are scored",
		    m == COMP_WEAVE_PF_MODE_QUEUE ? "queue" : (m == COMP_WEAVE_PF_MODE_GRID ? "grid" : "median"));
	}
	return (enum comp_weave_pf_mode)cached;
}

static void
weave_pf_log_summary(struct multi_compositor *mc, uint64_t now_ns, enum comp_weave_pf_mode mode)
{
	struct comp_weave_pf *pf = &MW(mc)->pf;
	const struct comp_weave_pf_stats st = comp_weave_pf_take_stats(pf, now_ns);
	const struct comp_weave_pf_grid_stats g = comp_weave_pf_take_grid_stats(pf);
	const struct comp_weave_pf_scores sc = comp_weave_pf_take_scores(pf);
	if (st.accepted == 0 && st.rejected == 0) {
		return;
	}
	U_LOG_I("#206: [weave] weave->scanout residual over 5 s (present feedback) - n=%" PRIu64
	        " median %.2f ms, min %.2f ms, max %.2f ms, rejected %" PRIu64,
	        st.accepted, st.median_ns / 1e6, st.min_ns / 1e6, st.max_ns / 1e6, st.rejected);
	const uint64_t stated = g.exact + g.late + g.early;
	const double sp = stated != 0 ? 100.0 / (double)stated : 0.0;
	U_LOG_I("#206: [weave] published (%s) stated minus actual scan-out of %" PRIu64 " weaves (unstated %" PRIu64
	        "): exact %.0f%% late %.0f%% early %.0f%%, median %+.2f ms, |err| p50 %.2f p95 %.2f max %.2f ms; "
	        "period %.3f ms, deadline %.2f ms; published grid %" PRIu64 " / median %" PRIu64 " / queue %" PRIu64
	        " / none %" PRIu64,
	        mode == COMP_WEAVE_PF_MODE_QUEUE ? "queue" : (mode == COMP_WEAVE_PF_MODE_GRID ? "grid" : "median"),
	        stated, g.unstated, g.exact * sp, g.late * sp, g.early * sp, g.err_median_ms, g.abs_err_p50_ms,
	        g.abs_err_p95_ms, g.abs_err_max_ms, g.period_ns / 1e6, g.deadline_ns / 1e6,
	        g.published[COMP_WEAVE_PF_SOURCE_GRID], g.published[COMP_WEAVE_PF_SOURCE_MEDIAN],
	        g.published[COMP_WEAVE_PF_SOURCE_QUEUE], g.published[COMP_WEAVE_PF_SOURCE_NONE]);
	const struct comp_weave_pf_score *m = &sc.by[COMP_WEAVE_PF_MEDIAN_ONLY];
	const struct comp_weave_pf_score *gr = &sc.by[COMP_WEAVE_PF_GRID];
	const struct comp_weave_pf_score *q = &sc.by[COMP_WEAVE_PF_QUEUE];
	const double fp = sc.frames != 0 ? 100.0 / (double)sc.frames : 0.0;
	U_LOG_I("#206: [weave] weave predictors over 5 s - the same %" PRIu64
	        " weaves, exact/late/early: median %.1f/%.1f/%.1f%% grid %.1f/%.1f/%.1f%% "
	        "queue %.1f/%.1f/%.1f%%; queue held back %" PRIu64 ", queue period %.3f ms, unqueued deadline %.2f ms",
	        sc.frames, m->exact * fp, m->late * fp, m->early * fp, gr->exact * fp, gr->late * fp, gr->early * fp,
	        q->exact * fp, q->late * fp, q->early * fp, sc.held_back, pf->queue.period_ns / 1e6,
	        pf->queue.deadline_ns / 1e6);
}

/*!
 * Stamp the weave about to run and publish its horizon to the DP. Call with
 * the weave mutex held, right before process_atlas, once per submit. A session
 * that never reported publishes nothing (the DP keeps its own default).
 * @ref weave_pf_record finishes it once the fence value is known.
 */
static void
weave_pf_publish(struct multi_compositor *mc, bool weave_frame_first)
{
	const uint64_t start_ns = os_monotonic_get_ns();
	MW(mc)->pf_joins = comp_weave_pf_begin_submit(&MW(mc)->pf, weave_frame_first);
	MW(mc)->pf_start_ns = start_ns;
	MW(mc)->pf_stated_ns = 0;
	U_ZERO(&MW(mc)->pf_all);
	U_ZERO(&MW(mc)->pf_display);
	// v23: every frame's start counts for the caller's frame interval.
	if (!MW(mc)->pf_joins) {
		comp_weave_ndt_note_frame(&MW(mc)->pf_ndt, start_ns);
	}
	if (!MW(mc)->pf_seen) {
		return;
	}

	const enum comp_weave_pf_mode mode = weave_pf_mode();
	MW(mc)->pf_all =
	    comp_weave_pf_state_all(&MW(mc)->pf, start_ns, start_ns, MW(mc)->pf_joins, WEAVE_PF_HORIZON_MAX_NS);
	enum comp_weave_pf_source source = COMP_WEAVE_PF_SOURCE_NONE;
	const uint64_t horizon_ns = comp_weave_pf_pick(&MW(mc)->pf_all, start_ns, mode, &source);
	if (horizon_ns == 0) {
		// Nothing in bounds: WARN on the good->bad edge only.
		if (!MW(mc)->pf_bad && comp_weave_pf_predict(&MW(mc)->pf, start_ns) > WEAVE_PF_HORIZON_MAX_NS) {
			MW(mc)->pf_bad = true;
			U_LOG_W(
			    "#206: weave present feedback - every predicted horizon is outside [0, 200] ms; NOT "
			    "published, the DP keeps its own default (a wrong fenceValue/present-time correlation, "
			    "or present times not on CLOCK_MONOTONIC)");
		}
	} else {
		MW(mc)->pf_bad = false;
	}
	if (source == COMP_WEAVE_PF_SOURCE_GRID && !MW(mc)->pf_grid_logged) {
		MW(mc)->pf_grid_logged = true;
		U_LOG_W(
		    "#206: weave present feedback - horizon now on the panel's vsync grid: period %.3f ms, "
		    "deadline offset %.2f ms, this weave's target %.2f ms out",
		    MW(mc)->pf.grid.period_ns / 1e6, MW(mc)->pf.deadline_ns / 1e6, horizon_ns / 1e6);
	}
	comp_weave_pf_note_publish(&MW(mc)->pf, source);
	xrt_display_processor_vk_set_predicted_scanout((struct xrt_display_processor_vk *)MW(mc)->dp, horizon_ns);
	MW(mc)->pf_stated_ns = horizon_ns != 0 ? start_ns + horizon_ns : 0;

	// v23: the caller gets back exactly what the DP was told, plus the next
	// submit's (comp_weave_next_display.h).
	const struct comp_weave_pf_display d =
	    comp_weave_pf_display_for(&MW(mc)->pf, source, start_ns, horizon_ns, &MW(mc)->pf_ndt, 0);
	if (d.valid) {
		MW(mc)->pf_display.valid = 1u;
		MW(mc)->pf_display.display_time_ns = (int64_t)d.display_ns;
		MW(mc)->pf_display.next_display_time_ns = (int64_t)d.next_display_ns;
		MW(mc)->pf_display.refresh_period_ns = (int64_t)d.refresh_period_ns;
	}

	if (start_ns - MW(mc)->pf_last_log_ns > WEAVE_PF_LOG_PERIOD_NS) {
		MW(mc)->pf_last_log_ns = start_ns;
		weave_pf_log_summary(mc, start_ns, mode);
	}
}

//! The weave @ref weave_pf_publish started signals MW(mc)->fence_value: remember it for the report.
static void
weave_pf_record(struct multi_compositor *mc)
{
	if (MW(mc)->pf_start_ns == 0) {
		return; // this submit never reached the weave
	}
	comp_weave_pf_record_weave(&MW(mc)->pf, MW(mc)->fence_value, MW(mc)->pf_start_ns, MW(mc)->pf_stated_ns,
	                           MW(mc)->pf_seen ? &MW(mc)->pf_all : NULL, MW(mc)->pf_joins);
	MW(mc)->pf_display_fence = MW(mc)->fence_value; // v23: pf_display is this weave's
	MW(mc)->pf_start_ns = 0;
}

static bool
weave_run_frame(struct vk_bundle *vk,
                struct multi_compositor *mc,
                struct comp_multi_weave_linux_slot *in,
                struct comp_multi_weave_linux_slot *ov,
                int32_t rect_x,
                int32_t rect_y,
                uint32_t rect_w,
                uint32_t rect_h,
                uint32_t rect_count,
                const struct xrt_rect *rects,
                bool weave_frame_first,
                const struct xrt_weave_atlas_layout *layout,
                uint32_t flat_rect_count,
                const struct xrt_rect *flat_rects,
                const struct weave_lift_set *lift,
                bool want_dmabuf_out,
                bool wait_acquire,
                bool want_release_fd,
                int *out_release_fd,
                uint32_t *out_width,
                uint32_t *out_height,
                uint64_t *out_fence_value,
                struct xrt_eye_positions *out_eyes,
                struct xrt_weave_woven_origin *out_origin)
{
	// Spec-v6 N-view atlas (#774): tiles contiguous from the top-left at
	// (content_view_w, content_view_h); crop the packed region if the atlas
	// is bigger (ADR-030 crop-before-DP) and weave once.
	const bool nview = (layout != NULL && layout->view_count > 0);
	uint32_t cvw = 0, cvh = 0, packed_w = 0, packed_h = 0;
	if (nview) {
		cvw = layout->content_view_w;
		cvh = layout->content_view_h;
		packed_w = layout->tile_columns * cvw;
		packed_h = layout->tile_rows * cvh;
		if (packed_w > in->w || packed_h > in->h) {
			U_LOG_E(
			    "weave(#1699) v6: packed region %ux%u exceeds input atlas %ux%u "
			    "(views=%u grid=%ux%u content=%ux%u)",
			    packed_w, packed_h, in->w, in->h, layout->view_count, layout->tile_columns,
			    layout->tile_rows, cvw, cvh);
			return false;
		}
	}

	// Output dims: v6 = one content view; batch = the (window-client-sized)
	// input; legacy = rect offset+extent.
	uint32_t want_w = 0, want_h = 0;
	if (nview) {
		want_w = cvw;
		want_h = cvh;
	} else if (rect_count > 0) {
		want_w = in->w;
		want_h = in->h;
	} else {
		want_w = (uint32_t)rect_x + rect_w;
		want_h = (uint32_t)rect_y + rect_h;
	}
	if (want_w == 0 || want_h == 0) {
		return false;
	}

	// (Re)allocate output (+ SBS scratch on the non-v6 paths) on resize, and
	// when a client asked for the other output kind (see out_kind_req).
	if (MW(mc)->out_image == VK_NULL_HANDLE || MW(mc)->out_w != want_w || MW(mc)->out_h != want_h ||
	    MW(mc)->out_is_dmabuf != want_dmabuf_out) {
		// Never yank resources out from under in-flight GPU work (the previous
		// frame was already waited; this also covers other queue users).
		weave_queue_wait_idle(vk);
		weave_release_output(vk, mc);
		weave_release_scratch(vk, mc);
		const bool created = want_dmabuf_out ? weave_create_output_dmabuf(vk, mc, want_w, want_h)
		                                     : weave_create_output_opaque(vk, mc, want_w, want_h);
		if (!created) {
			weave_release_output(vk, mc);
			return false;
		}
		if (!nview) {
			if (!weave_create_local(vk, want_w * 2, want_h, &MW(mc)->sbs_image, &MW(mc)->sbs_memory,
			                        &MW(mc)->sbs_view)) {
				return false;
			}
			MW(mc)->sbs_w = want_w * 2;
			MW(mc)->sbs_h = want_h;
			MW(mc)->sbs_first_use = true;
		}
		// The first output is a WARN; a re-allocation follows every resize step.
		U_LOG_IFL((MW(mc)->out_allocs_logged == 0 ? U_LOGGING_WARN : U_LOGGING_INFO), u_log_get_global_level(),
		          "weave(#1699): output %ux%u (%s layout), exported %s %" PRIu64 " bytes", want_w, want_h,
		          nview ? "v6 N-view" : (rect_count > 0 ? "v3 batch" : "legacy"),
		          want_dmabuf_out ? "dma-buf" : "OPAQUE_FD", (uint64_t)MW(mc)->out_size);
		MW(mc)->out_allocs_logged++;
	}

	// v6 crop staging: (re)create when the packed region is smaller than the
	// input. Zero-copy (packed == input) samples the input directly.
	// A v6 frame carrying lifted rects never samples the caller's buffer in
	// place: the lift writes into the crop copy (XR_DXR_lift §6).
	const bool lift_requested = lift != NULL && lift->count > 0;
	// XR_DXR_cursor_depth v10: this submit's weave-rect cursor. A submit that
	// chained no request costs the one test inside (ADR-046 section 0); one
	// that did never samples the caller's buffer in place either - the cursor
	// is drawn into the crop copy, never into the caller's input.
	struct comp_multi_weave_cursor_draw cursor_draw;
	const bool cursor_requested =
	    weave_cursor_begin(vk, mc, rect_count, rects, layout, want_w, want_h, lift, &cursor_draw);
	const bool v6_zero_copy =
	    nview && !lift_requested && !cursor_requested && (packed_w == in->w && packed_h == in->h);
	if (nview && !v6_zero_copy &&
	    (MW(mc)->crop_image == VK_NULL_HANDLE || MW(mc)->crop_w != packed_w || MW(mc)->crop_h != packed_h)) {
		weave_queue_wait_idle(vk);
		weave_release_crop(vk, mc);
		if (!weave_create_local(vk, packed_w, packed_h, &MW(mc)->crop_image, &MW(mc)->crop_memory,
		                        &MW(mc)->crop_view)) {
			return false;
		}
		MW(mc)->crop_w = packed_w;
		MW(mc)->crop_h = packed_h;
		MW(mc)->crop_first_use = true;
	}

	// #2207: file-trigger capture. One poll per submit; only a submit that
	// consumed a trigger records readbacks (input / atlas / woven) below and
	// writes the PNGs after its own completion.
	const bool capturing = comp_multi_weave_capture_begin(&MW(mc)->capture, vk);

	// ---- Record ----
	// Stage B: the caller's acquire sync_file, imported into acquire_sem, is
	// waited by this frame's FIRST submit at ALL_COMMANDS — not just TRANSFER |
	// FRAGMENT — because the FOREIGN acquire barriers (and the output's
	// UNDEFINED transition, which the fence also guards: it covers the caller's
	// reads of the previous output) source TOP_OF_PIPE, which a narrower wait
	// stage would not order behind the fence.
	bool acquire_wait_pending = wait_acquire;
	const VkPipelineStageFlags acquire_wait_stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	VkCommandBuffer cmd = MW(mc)->cmd;
	vk->vkResetCommandBuffer(cmd, 0);
	VkCommandBufferBeginInfo begin = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	if (vk->vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
		return false;
	}
	// XR_DXR_lift §6: lift this submit's rects (false = weave them as drawn).
	const bool lifting = lift_requested && comp_multi_weave_lift_begin(&MW(mc)->lift, vk, lift->count);

	VkImageSubresourceRange range = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1};

	// Take the input from the producer's queue family (GENERAL both sides).
	// Mandatory for external memory: without the acquire, the producer's
	// writes are not guaranteed visible (and a compressed / aux-surface
	// image may not be resolved) on this queue.
	const VkPipelineStageFlags in_stage =
	    v6_zero_copy ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
	const VkAccessFlags in_access = v6_zero_copy ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT;
	weave_acquire_slot(vk, cmd, in, in_stage, in_access);
	in->first_use = false;
	if (capturing) {
		// The caller's buffer exactly as received (GENERAL, just acquired).
		comp_multi_weave_capture_record(&MW(mc)->capture, vk, cmd, COMP_MULTI_WEAVE_CAPTURE_INPUT, in->image,
		                                in->w, in->h, in->format, VK_IMAGE_LAYOUT_GENERAL, in_stage, in_access);
	}

	VkImage dp_src_image = MW(mc)->sbs_image;
	VkImageView dp_src_view = MW(mc)->sbs_view;
	uint32_t atlas_view_w = MW(mc)->out_w;
	uint32_t atlas_view_h = MW(mc)->out_h;
	uint32_t grid_cols = 2, grid_rows = 1;
	VkImageLayout in_layout = VK_IMAGE_LAYOUT_GENERAL; // where the input sits after the reads
	VkFormat dp_src_format = WEAVE_VK_FORMAT;
	uint32_t dp_src_w = MW(mc)->sbs_w, dp_src_h = MW(mc)->sbs_h;

	if (nview) {
		if (v6_zero_copy) {
			// The packed atlas fills the input exactly — sample it directly.
			weave_layout_barrier(vk, cmd, in->image, VK_IMAGE_LAYOUT_GENERAL,
			                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, VK_ACCESS_SHADER_READ_BIT,
			                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
			in_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
			dp_src_image = in->image;
			dp_src_view = in->view;
			dp_src_format = in->format; // a stage-B RGBA input is sampled as RGBA
			dp_src_w = in->w;
			dp_src_h = in->h;
		} else {
			// Crop the top-left packed region: ONE box copy.
			weave_layout_barrier(vk, cmd, in->image, VK_IMAGE_LAYOUT_GENERAL,
			                     VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, 0, VK_ACCESS_TRANSFER_READ_BIT,
			                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
			in_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			weave_layout_barrier(vk, cmd, MW(mc)->crop_image,
			                     MW(mc)->crop_first_use ? VK_IMAGE_LAYOUT_UNDEFINED
			                                            : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT,
			                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			                     VK_PIPELINE_STAGE_TRANSFER_BIT);
			MW(mc)->crop_first_use = false;

			if (in->format == WEAVE_VK_FORMAT) {
				VkImageCopy copy = {
				    .srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
				    .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
				    .extent = {packed_w, packed_h, 1},
				};
				vk->vkCmdCopyImage(cmd, in->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				                   MW(mc)->crop_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
			} else {
				// A stage-B RGBA input (DRM ABGR8888) into the BGRA staging:
				// vkCmdCopyImage would copy raw bytes (R/B swapped); a 1:1
				// blit converts the channel order.
				VkImageBlit blit = {
				    .srcSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
				    .srcOffsets = {{0, 0, 0}, {(int32_t)packed_w, (int32_t)packed_h, 1}},
				    .dstSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
				    .dstOffsets = {{0, 0, 0}, {(int32_t)packed_w, (int32_t)packed_h, 1}},
				};
				vk->vkCmdBlitImage(cmd, in->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
				                   MW(mc)->crop_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
				                   VK_FILTER_NEAREST);
			}

			VkImageLayout crop_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
			if (lifting) {
				// The lift reads tile 0 and writes every tile of the crop: GENERAL.
				weave_layout_barrier(vk, cmd, MW(mc)->crop_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				                     VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT,
				                     VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
				                     VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
				weave_lift_record_nview(mc, cmd, layout, rect_count, rects, lift);
				crop_layout = VK_IMAGE_LAYOUT_GENERAL;
			}
			weave_layout_barrier(vk, cmd, MW(mc)->crop_image, crop_layout,
			                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
			                     VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
			dp_src_image = MW(mc)->crop_image;
			dp_src_view = MW(mc)->crop_view;
			dp_src_w = MW(mc)->crop_w;
			dp_src_h = MW(mc)->crop_h;
		}
		atlas_view_w = cvw;
		atlas_view_h = cvh;
		grid_cols = layout->tile_columns;
		grid_rows = layout->tile_rows;
	} else {
		// Batch / legacy: the input stays in GENERAL (the acquire above
		// already made the producer's writes visible to TRANSFER reads).

		// Scratch -> TRANSFER_DST (persists across frames: stale regions
		// from closed elements re-weave harmlessly; the caller composites
		// back only its current rects).
		weave_layout_barrier(
		    vk, cmd, MW(mc)->sbs_image,
		    MW(mc)->sbs_first_use ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
		    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
		MW(mc)->sbs_first_use = false;

		// v5 firstChunk (browser#22): clear the SBS scratch to premultiplied
		// transparent on the first submit of a frame.
		if (weave_frame_first) {
			VkClearColorValue sbs_transparent = {.float32 = {0.0f, 0.0f, 0.0f, 0.0f}};
			vk->vkCmdClearColorImage(cmd, MW(mc)->sbs_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			                         &sbs_transparent, 1, &range);
			// Order the whole-image clear before the per-rect blits.
			weave_layout_barrier(vk, cmd, MW(mc)->sbs_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
			                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
			                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
			                     VK_PIPELINE_STAGE_TRANSFER_BIT);
		}

		// Un-squeeze each rect's SBS halves into the two atlas tiles: left half ->
		// left tile at the rect's window position (stretched to full rect width),
		// right half -> right tile offset by out_w. A LINEAR blit clamps at the
		// edge of the whole SOURCE IMAGE, not at srcOffsets, so stretching straight
		// out of the input would read 25 % of the texel beyond each half-rect (the
		// caller's never-cleared ring on the outer edges = a dark 1-px border; the
		// other eye at the midline). Each half is therefore first copied 1:1 into
		// an image of exactly its size and that WHOLE image is stretched: the edge
		// clamp is then the half-rect's own outermost texel centres. Odd widths
		// keep the split they always had: left = rw / 2, right = the rest.
		struct xrt_rect legacy_rect = {
		    .offset = {.w = 0, .h = 0},
		    .extent = {.w = (int)want_w, .h = (int)want_h},
		};
		const struct xrt_rect *blit_rects = rect_count > 0 ? rects : &legacy_rect;
		uint32_t blit_count = rect_count > 0 ? rect_count : 1;
		if (blit_count > COMP_MULTI_WEAVE_EYE_STAGE_SLOTS) {
			blit_count = COMP_MULTI_WEAVE_EYE_STAGE_SLOTS; // The IPC server already rejects more.
		}

		VkImageBlit eye_blits[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2];
		VkImage eye_src[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2]; // VK_NULL_HANDLE = straight from the input.
		VkImage stage_images[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2];
		VkImageCopy stage_copies[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2];
		VkImageMemoryBarrier stage_barriers[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2];
		uint32_t eye_count = 0;
		uint32_t staged_count = 0;
		const VkImageSubresourceLayers color_layer = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1};

		// Under a 2D layer the DP softens each tile's hole edge: give that edge the tile's own colour
		// to blend with, not the cleared scratch (ADR-027 hole-edge contract). Batch submits only:
		// the legacy layout's one rect is the whole window, so it has no margin.
		const bool extend_edges = ov != NULL && rect_count > 0;
		struct weave_edge_blit edge_blits[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2 * 4];
		int32_t eye_geom[COMP_MULTI_WEAVE_EYE_STAGE_SLOTS * 2][7]; // src_x, src_w, rx, ry, rw, rh, tile_x
		uint32_t edge_count = 0;

		for (uint32_t i = 0; i < blit_count; i++) {
			// xrt_offset names its fields w/h; they hold x/y here.
			int32_t rx = blit_rects[i].offset.w;
			int32_t ry = blit_rects[i].offset.h;
			int32_t rw = blit_rects[i].extent.w;
			int32_t rh = blit_rects[i].extent.h;
			if (rw <= 0 || rh <= 0) {
				continue;
			}
			// Clamp to the input.
			if (rx < 0 || ry < 0 || (uint32_t)(rx + rw) > in->w || (uint32_t)(ry + rh) > in->h) {
				continue;
			}
			int32_t half = rw / 2;
			if (half <= 0) {
				continue;
			}
			// XR_DXR_lift §6: a lifted rect holds 2D, not SBS (drawn below).
			if (lifting && rect_count > 0 && weave_lift_binding(lift, i) != NULL) {
				continue;
			}

			// Tile position = the rect's own window position (1:1 vertically).
			const int32_t dx0 = rx;
			const int32_t dy0 = ry;
			const int32_t dx1 = rx + rw;
			const int32_t dy1 = ry + rh;
			const int32_t src_x[2] = {rx, rx + half};
			const int32_t src_w[2] = {half, rw - half};
			const int32_t tile_x[2] = {0, (int32_t)MW(mc)->out_w}; // Right tile (+out_w).
			for (uint32_t e = 0; e < 2; e++) {
				VkImage stage =
				    weave_eye_stage_get(vk, mc, i, e, (uint32_t)src_w[e], (uint32_t)rh, in->format);
				eye_blits[eye_count] = (VkImageBlit){
				    .srcSubresource = color_layer,
				    .srcOffsets = {{src_x[e], ry, 0}, {src_x[e] + src_w[e], ry + rh, 1}},
				    .dstSubresource = color_layer,
				    .dstOffsets = {{tile_x[e] + dx0, dy0, 0}, {tile_x[e] + dx1, dy1, 1}},
				};
				if (stage != VK_NULL_HANDLE) {
					// Stretch the WHOLE staged image instead of the input sub-rect.
					eye_blits[eye_count].srcOffsets[0] = (VkOffset3D){0, 0, 0};
					eye_blits[eye_count].srcOffsets[1] = (VkOffset3D){src_w[e], rh, 1};
					stage_images[staged_count] = stage;
					stage_copies[staged_count] = (VkImageCopy){
					    .srcSubresource = color_layer,
					    .srcOffset = {src_x[e], ry, 0},
					    .dstSubresource = color_layer,
					    .dstOffset = {0, 0, 0},
					    .extent = {(uint32_t)src_w[e], (uint32_t)rh, 1},
					};
					// Fully overwritten by the copy: discard from UNDEFINED. The
					// TRANSFER src scope orders it after an earlier submit's
					// stretch read of the same image (WAR — execution only).
					stage_barriers[staged_count] = (VkImageMemoryBarrier){
					    .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
					    .srcAccessMask = 0,
					    .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
					    .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
					    .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
					    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
					    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
					    .image = stage,
					    .subresourceRange = range,
					};
					staged_count++;
				}
				eye_src[eye_count] = stage;
				eye_geom[eye_count][0] = src_x[e];
				eye_geom[eye_count][1] = src_w[e];
				eye_geom[eye_count][2] = rx;
				eye_geom[eye_count][3] = ry;
				eye_geom[eye_count][4] = rw;
				eye_geom[eye_count][5] = rh;
				eye_geom[eye_count][6] = tile_x[e];
				eye_count++;
			}
		}

		if (staged_count > 0) {
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
			                         0, NULL, 0, NULL, staged_count, stage_barriers);
			for (uint32_t k = 0; k < staged_count; k++) {
				vk->vkCmdCopyImage(cmd, in->image, VK_IMAGE_LAYOUT_GENERAL, stage_images[k],
				                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &stage_copies[k]);
			}
			// Copy writes -> stretch reads.
			for (uint32_t k = 0; k < staged_count; k++) {
				stage_barriers[k].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
				stage_barriers[k].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
				stage_barriers[k].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
				stage_barriers[k].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
			}
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
			                         0, NULL, 0, NULL, staged_count, stage_barriers);
		}

		// Edge margins first, so every tile (and a neighbouring tile) overwrites them. NEAREST: a
		// one-texel source span replicates that texel exactly, with no bleed from beyond the rect.
		if (extend_edges) {
			for (uint32_t k = 0; k < eye_count; k++) {
				const int32_t *g = eye_geom[k];
				const bool staged = eye_src[k] != VK_NULL_HANDLE;
				edge_count += weave_edge_blits_append(
				    &edge_blits[edge_count], staged ? eye_src[k] : in->image,
				    staged ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL,
				    staged ? 0 : g[0], staged ? 0 : g[3], g[1], g[5], g[6], (int32_t)MW(mc)->out_w,
				    (int32_t)MW(mc)->out_h, g[2], g[3], g[4], g[5]);
			}
			for (uint32_t k = 0; k < edge_count; k++) {
				vk->vkCmdBlitImage(cmd, edge_blits[k].src, edge_blits[k].src_layout, MW(mc)->sbs_image,
				                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &edge_blits[k].blit,
				                   VK_FILTER_NEAREST);
			}
			if (edge_count > 0) {
				// Margin writes before the stretches that overwrite part of them (WAW).
				weave_layout_barrier(vk, cmd, MW(mc)->sbs_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
				                     VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
				                     VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				                     VK_PIPELINE_STAGE_TRANSFER_BIT);
			}
		}

		// Stretches, in rect order (a later rect still overwrites an overlapping
		// earlier one).
		for (uint32_t k = 0; k < eye_count; k++) {
			const bool staged = eye_src[k] != VK_NULL_HANDLE;
			VkImage src = staged ? eye_src[k] : in->image;
			VkImageLayout src_layout =
			    staged ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_GENERAL;
			vk->vkCmdBlitImage(cmd, src, src_layout, MW(mc)->sbs_image,
			                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &eye_blits[k], VK_FILTER_LINEAR);
		}

		// XR_DXR_lift §6: the lifted rects, after the squeezed ones.
		if (lifting && rect_count > 0) {
			weave_lift_record_batch(mc, cmd, in, rect_count, rects, lift);
		}

		// Scratch -> SHADER_READ for the DP sample.
		weave_layout_barrier(vk, cmd, MW(mc)->sbs_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
		                     VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
	}

	// XR_DXR_cursor_depth v10: the weave-rect cursor, into every view of the
	// hovered rect in the atlas the DP is about to sample (the SBS scratch or
	// the v6 crop, both SHADER_READ_ONLY here; never the zero-copy input - a
	// submit with a request does not take that path). Before the capture's
	// atlas stage and the self-submitting split, so both see it.
	if (cursor_requested && cursor_draw.quad_count > 0 && !v6_zero_copy) {
		weave_cursor_record(vk, mc, cmd, &cursor_draw, dp_src_image, dp_src_view, dp_src_w, dp_src_h);
	}

	// Output -> COLOR_ATTACHMENT. Fully re-rendered every submit, so the
	// discard from UNDEFINED is fine — and needs no acquire from the
	// caller's family: contents that are not preserved need no transfer.
	weave_layout_barrier(vk, cmd, MW(mc)->out_image, VK_IMAGE_LAYOUT_UNDEFINED,
	                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, 0, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
	                     VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

	weave_feed_dp_geometry(mc);
	// v12 (browser-pvt#180): THE origin this weave is phase-locked to — the
	// geometry just fed to the DP, read under the engine lock that also
	// serialises every bind. Snapshotted here, in the weave's own storage, and
	// committed below only if the weave goes out: the same per-weave capture as
	// the in-process compositor's comp_vk_native_wl_geom_last_rect.
	const struct xrt_weave_woven_origin woven = {
	    .valid = MW(mc)->have_geometry,
	    .x = MW(mc)->have_geometry ? MW(mc)->win_x : 0,
	    .y = MW(mc)->have_geometry ? MW(mc)->win_y : 0,
	    .logical_valid = MW(mc)->have_geometry && MW(mc)->win_logical.valid,
	    .logical_x = MW(mc)->win_logical.valid ? MW(mc)->win_logical.x : 0,
	    .logical_y = MW(mc)->win_logical.valid ? MW(mc)->win_logical.y : 0,
	    .logical_scale = MW(mc)->win_logical.valid ? MW(mc)->win_logical.scale : 0.0f,
	    .serial = 0, // assigned on success
	};

	// #2218 item 6: per-screen display processors. Batch / v6 only (both weave
	// the WHOLE window as one canvas, which is what the segment table cuts) and
	// only while the output IS the window (v6 at viewScale 1); never in mono 2D
	// (one flat view, no weave) or with a self-submitting DP (its own submit
	// could not be ordered after the per-segment crops). Every other frame —
	// and every one-screen system, where the manager never enables — is the
	// single-DP weave below, byte for byte.
	bool seg_split = false;
#ifdef COMP_MULTI_WEAVE_HAVE_SEGMENTS
	{
		const bool mono_frame = MW(mc)->mono_in_2d && MW(mc)->hw_2d_confirmed;
		const bool whole_window = (nview || rect_count > 0) && MW(mc)->have_geometry &&
		                          MW(mc)->out_w == MW(mc)->win_w && MW(mc)->out_h == MW(mc)->win_h;
		// A window object is never woven per screen (XR_DXR_weave v27): only
		// the session screen has a mask and one writer today, so a window
		// object wholly on another screen is told FLAT_NO_SCREEN
		// (weave_window_pre_submit) and one that straddles weaves its part on
		// the session screen, the rest flat (the off-panel rule below).
		const bool may_split = whole_window && !mono_frame && !MW(mc)->win_object &&
		                       !xrt_display_processor_is_self_submitting(MW(mc)->dp);
		// ADR-047 Amendment 10: every submit with a placed window follows the
		// view size; only the frames above may also be woven per screen.
		if (MW(mc)->have_geometry) {
			seg_split = weave_segs_update(vk, mc, may_split);
		} else {
			weave_publish(mc, false, NULL, NULL);
		}
		MW(mc)->segs_split = seg_split;
	}
#endif

	// Off-panel 2D (#1654): the bands of the output that are not on the panel.
	// A window entirely off the panel is one band covering the whole output,
	// and then the weave is skipped — nothing of it would be seen. A window
	// woven per screen (above) takes the per-screen rule instead: its parts off
	// every DP-backed screen are painted flat by the segment record.
	struct u_wl_rect_px offpanel[4];
	bool skip_weave = false;
	uint32_t offpanel_count = seg_split ? 0u : weave_offpanel_bands(mc, nview, offpanel, &skip_weave);
	bool blend_begun = false;

	// Spec v13 (XrWeaveSubmitMonoIn2DDXR): mono while the hardware is 2D. The
	// whole output becomes ONE flat band — exactly the "entirely off the panel"
	// case above: no weave, the flat view (below: a stereo pair's LEFT view —
	// each batch rect's left half unsqueezed; N > 2 views, the one nearest the
	// display axis) painted in register with the window at full output
	// resolution. Gated on the CONFIRMED hardware state, not on the caller's
	// own request, so the content goes flat only while the lens is really
	// dropped (a DP that rejected the 2D request keeps the weave); it ends on
	// the first submit after the confirmed state is 3D again.
	const bool mono = MW(mc)->mono_in_2d && MW(mc)->hw_2d_confirmed;
	if (mono != MW(mc)->mono_active) {
		MW(mc)->mono_active = mono;
		U_LOG_W("weave(v13): %s",
		        mono ? "MONO — hardware 2D and the caller asked for one view: the flat view (stereo: the left "
		               "view) is painted over the whole output, no weave"
		             : (MW(mc)->mono_in_2d ? "weave resumed (the hardware is 3D again)"
		                                   : "weave resumed (the caller no longer asks for mono)"));
	}
	if (mono) {
		offpanel[0] = (struct u_wl_rect_px){0, 0, (int32_t)MW(mc)->out_w, (int32_t)MW(mc)->out_h};
		offpanel_count = 1;
		skip_weave = true;
	}

	// 2D under the lens (ADR-027 Amendment): offer the v4 overlay to the DP so
	// it composites the layer INSIDE the weave and band-limits it for the lens,
	// instead of the post-weave blend below (which aliases per eye wherever the
	// lens is on). Only when this frame weaves and the layer is exactly the
	// output (= the process_atlas target) size — the slot's contract. The layer
	// is taken from the producer and put in SHADER_READ_ONLY here, BEFORE the
	// self-submitting split below, so it is ready when the DP's reads execute
	// whichever command buffer they land in. A DP that declines (no slot, no SR
	// compose, transparency, 2D content, ...) leaves the post-weave blend to do
	// exactly what it did before; the layer is then already acquired.
	struct xrt_display_processor_vk *dp_vk = (struct xrt_display_processor_vk *)MW(mc)->dp;
	bool ov_acquired = false; // ov taken from the producer and in SHADER_READ_ONLY_OPTIMAL
	bool ov_in_dp = false;    // the DP composites ov in this frame's process_atlas
	// Not while woven per screen: the layer is window-sized and a DP composites
	// it over its whole target, which no segment DP covers — the post-weave
	// blend composites it instead (the Windows #1884 rule).
	if (ov != NULL && !skip_weave && !seg_split && ov->w == MW(mc)->out_w && ov->h == MW(mc)->out_h &&
	    xrt_display_processor_vk_supports_overlay_2d(dp_vk)) {
		weave_acquire_slot(vk, cmd, ov, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
		weave_layout_barrier(vk, cmd, ov->image, VK_IMAGE_LAYOUT_GENERAL,
		                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0, VK_ACCESS_SHADER_READ_BIT,
		                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
		ov->first_use = false;
		ov_acquired = true;
		// v15 strength first: the D3D11 order, and a DP may key its weave on both.
		xrt_display_processor_vk_set_overlay_2d_filter_strength(dp_vk, MW(mc)->overlay_filter_strength);
		// v14 "unchanged" is the caller's claim against ITS previous submit.
		// After a stale overlay was ignored (weave_overlay_gate) the DP's
		// cached layer is older than that, so the first offer after it says
		// "changed" whatever the caller claimed.
		const bool unchanged = MW(mc)->overlay_unchanged && !MW(mc)->overlay_force_changed;
		MW(mc)->overlay_force_changed = false;
		ov_in_dp = xrt_display_processor_vk_set_overlay_2d(dp_vk, ov->view, (VkFormat_XDP)ov->format, ov->w,
		                                                   ov->h, XRT_ATLAS_ENCODING_ENCODED, unchanged);
	}
	if (ov != NULL) {
		const uint8_t verdict = ov_in_dp ? 2u : 1u;
		if (verdict != MW(mc)->overlay_in_dp) {
			MW(mc)->overlay_in_dp = verdict;
			U_LOG_W("weave: 2D overlay (%ux%u) %s", ov->w, ov->h,
			        ov_in_dp ? "composited by the display processor INSIDE the weave (2D under the lens)"
			                 : "blended post-weave by the runtime (the DP did not take it this frame)");
		}
	}

	// #2207: the atlas the DP is about to consume (SBS scratch / v6 crop / the
	// zero-copy input — all in SHADER_READ_ONLY here), lifted views included.
	// Recorded before the self-submitting split, so it reads what the DP reads.
	if (capturing) {
		comp_multi_weave_capture_record(&MW(mc)->capture, vk, cmd, COMP_MULTI_WEAVE_CAPTURE_ATLAS, dp_src_image,
		                                dp_src_w, dp_src_h, dp_src_format,
		                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		                                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT);
	}

	// SELF-SUBMITTING DP ORDERING (Android #1036's one-frame trail fix): a
	// DP that submits its own batch during process_atlas would otherwise
	// execute BEFORE this frame's blits (still unsubmitted in cmd). Flush
	// the pre-weave batch first; same-queue submission order then puts the
	// DP's batch after it. The final submit + fence below retire both.
	const bool self_submits = xrt_display_processor_is_self_submitting(MW(mc)->dp);
	if (self_submits && !skip_weave && debug_get_bool_option_dxr_linux_weave_split()) {
		if (vk->vkEndCommandBuffer(cmd) != VK_SUCCESS) {
			U_LOG_E("weave(#1699): vkEndCommandBuffer (pre-weave) failed");
			return false;
		}
		VkSubmitInfo pre_submit = {
		    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
		    .waitSemaphoreCount = acquire_wait_pending ? 1u : 0u,
		    .pWaitSemaphores = &MW(mc)->acquire_sem,
		    .pWaitDstStageMask = &acquire_wait_stage,
		    .commandBufferCount = 1,
		    .pCommandBuffers = &cmd,
		};
		vk_queue_lock(vk->main_queue);
		VkResult pre_ret = vk->vkQueueSubmit(vk->main_queue->queue, 1, &pre_submit, VK_NULL_HANDLE);
		vk_queue_unlock(vk->main_queue);
		if (pre_ret != VK_SUCCESS) {
			U_LOG_E("weave(#1699): pre-weave vkQueueSubmit failed: %s", vk_result_string(pre_ret));
			return false;
		}
		cmd = MW(mc)->cmd_post;
		vk->vkResetCommandBuffer(cmd, 0);
		if (vk->vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
			U_LOG_E("weave(#1699): vkBeginCommandBuffer (post-weave) failed");
			return false;
		}
		if (acquire_wait_pending) {
			// The acquire semaphore was consumed by the pre-weave batch; the
			// overlay's FOREIGN acquire below sources TOP_OF_PIPE, so chain
			// this batch behind everything submitted before it (which waited
			// the caller's fence) with one full execution + memory dependency.
			VkMemoryBarrier mb = {
			    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
			    .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
			    .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
			};
			vk->vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
			                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
			acquire_wait_pending = false;
		}
	}

	// XR_DXR_weave v21-v23: the forward horizon of THIS weave, published to
	// the DP before its process_atlas (a no-op until the caller reports).
	weave_pf_publish(mc, weave_frame_first);

	// ONE process_atlas per submit. Legacy/batch: 2x1 SBS, per-eye dims =
	// the window. v6: the caller's grid at content_view dims. A
	// self-submitting DP gets VK_NULL_HANDLE (xrt_display_processor
	// contract; it records into its own buffer).
	if (seg_split) {
#ifdef COMP_MULTI_WEAVE_HAVE_SEGMENTS
		// #2218 item 6: crop each segment's views, weave each with its
		// screen's DP over its canvas (the engine's DP first, for the default
		// screen's part, phased by weave_feed_dp_geometry above), flat 2D
		// where nothing can weave.
		xrt_display_processor_set_target_color_view(MW(mc)->dp, MW(mc)->out_view);
		const struct comp_vk_native_segments_frame sf = {
		    .cmd = cmd,
		    .is_repaint = false,
		    .src_image = dp_src_image,
		    .src_format = dp_src_format,
		    .view_width = atlas_view_w,
		    .view_height = atlas_view_h,
		    .tile_columns = grid_cols,
		    .tile_rows = grid_rows,
		    .target_fb = MW(mc)->out_fb,
		    .target_image = MW(mc)->out_image,
		    .target_view = MW(mc)->out_view,
		    .target_width = MW(mc)->out_w,
		    .target_height = MW(mc)->out_h,
		    .target_format = WEAVE_VK_FORMAT,
		    .canvas = {0, 0, MW(mc)->out_w, MW(mc)->out_h},
		    .content = NULL,                 // one view set (no per-segment views on this path)
		    .transparent_background = false, // the engine never declares transparency to its DP
		    .atlas_encoding = -1,            // nor an atlas encoding
		    .primary_dp = MW(mc)->dp,
		    // ADR-047 Amendment 10: each other screen's DP draws THAT screen's
		    // entry for the session's slot (its confirmed 2D/3D state).
		    .active_slot = MW(mc)->hw_2d_confirmed ? 0u : 1u,
		};
		(void)comp_vk_native_segments_record(MW(mc)->segs, &sf);
		// The record leaves the target in PRESENT_SRC_KHR (the DP contract it
		// shares with the in-process compositor); everything below continues
		// from COLOR_ATTACHMENT_OPTIMAL.
		weave_layout_barrier(vk, cmd, MW(mc)->out_image, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
		                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
		                     VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
		                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
#endif
	} else if (!skip_weave) {
		xrt_display_processor_set_target_color_view(MW(mc)->dp, MW(mc)->out_view);
		xrt_display_processor_process_atlas(MW(mc)->dp, self_submits ? VK_NULL_HANDLE : cmd, //
		                                    (VkImage_XDP)dp_src_image, dp_src_view,          //
		                                    atlas_view_w, atlas_view_h,                      //
		                                    grid_cols, grid_rows,                            //
		                                    (VkFormat_XDP)dp_src_format,                     //
		                                    MW(mc)->out_fb,                                  //
		                                    (VkImage_XDP)MW(mc)->out_image,                  //
		                                    MW(mc)->out_w, MW(mc)->out_h,                    //
		                                    (VkFormat_XDP)WEAVE_VK_FORMAT,                   //
		                                    0, 0, 0, 0);
	}

	// THE flat view, shared by every flat path below (off-panel bands, mono in
	// 2D, non-batch flat regions) so they are in register with each other:
	// view 0 for 1-2 views (a stereo pair's LEFT view), else the view whose eye
	// is nearest the display axis (u_weave_flat_view_index). Eye offsets are
	// read only on an N > 2 grid (one DP query, the same one the reply makes).
	uint32_t flat_view = 0;
	{
		const uint32_t tiles = grid_cols * grid_rows;
		if (tiles > 2) {
			struct xrt_eye_positions fe = {0};
			float fx[ARRAY_SIZE(fe.eyes)];
			uint32_t fn = 0;
			if (xrt_display_processor_get_predicted_eye_positions(MW(mc)->dp, &fe) && fe.valid) {
				fn = fe.count < ARRAY_SIZE(fe.eyes) ? fe.count : (uint32_t)ARRAY_SIZE(fe.eyes);
				for (uint32_t i = 0; i < fn; i++) {
					fx[i] = fe.eyes[i].x;
				}
			}
			flat_view = u_weave_flat_view_index(tiles, fn > 0 ? fx : NULL, fn);
		}
	}

	// Off-panel bands -> flat 2D, from the flat view of the atlas the DP
	// consumed (for a stereo pair, the left view). After the weave and BEFORE
	// the v4 overlay, as in-process (#1654): 2D overlays are composited over
	// the bands too, so they stay readable on both sides of the seam. Here,
	// while the input is still in the layout the weave sampled it in (the
	// zero-copy v6 source IS the input).
	if (offpanel_count > 0) {
		weave_paint_offpanel(vk, mc, cmd, offpanel, offpanel_count, dp_src_view, dp_src_w, dp_src_h,
		                     (flat_view % grid_cols) * atlas_view_w, (flat_view / grid_cols) * atlas_view_h,
		                     &blend_begun);
	}

	// Flat regions (spec v8) -> flat 2D, AFTER the off-panel bands (a popup
	// that is also off the panel must still show the popup) and before the v4
	// overlay. Source: for a batch submit the input page itself, 1:1 — the
	// flat region IS page content (a popup / menu / DOM over 3D), and the
	// input is window-sized in register with the output; otherwise (v6 /
	// legacy, where the input holds views, not a page) the flat view the
	// off-panel bands use.
	struct u_wl_rect_px flat[WEAVE_FLAT_MAX_RECTS];
	const uint32_t flat_count = weave_flat_rects(mc, nview, flat_rect_count, flat_rects, flat);
	{
		if (flat_count > 0) {
			const bool page_source = !nview && rect_count > 0;
			if (page_source) {
				// The batch input sat in GENERAL for the TRANSFER blits;
				// sample it in SHADER_READ_ONLY and put it back.
				weave_layout_barrier(vk, cmd, in->image, VK_IMAGE_LAYOUT_GENERAL,
				                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
				                     VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
				                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
				weave_paint_offpanel(vk, mc, cmd, flat, flat_count, in->view, in->w, in->h, 0, 0,
				                     &blend_begun);
				weave_layout_barrier(vk, cmd, in->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
				                     VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, 0,
				                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
			} else {
				weave_paint_offpanel(vk, mc, cmd, flat, flat_count, dp_src_view, dp_src_w, dp_src_h,
				                     (flat_view % grid_cols) * atlas_view_w,
				                     (flat_view / grid_cols) * atlas_view_h, &blend_begun);
			}
		}
	}

	// Input back to GENERAL (if a v6 path moved it) and released to the
	// producer's family, so its next writes land in a defined state.
	if (in_layout != VK_IMAGE_LAYOUT_GENERAL) {
		weave_layout_barrier(vk, cmd, in->image, in_layout, VK_IMAGE_LAYOUT_GENERAL, in_access, 0, in_stage,
		                     in_stage);
	}
	weave_release_slot(vk, cmd, in, in_stage, in_access);

	// v4 overlay atlas (browser#18): composite the caller's window-sized
	// premultiplied 2D atlas OVER the woven output — not woven, drawn after
	// process_atlas onto the same attachment. When the DP already composited it
	// inside the weave (ov_in_dp), only the off-panel bands and flat regions
	// painted over the weave above need it again: those were cleared and
	// re-painted flat, so the layer is redrawn there (and only there), keeping
	// 2D readable on both sides of a seam exactly as before.
	if (ov != NULL) {
		struct u_wl_rect_px redo[ARRAY_SIZE(offpanel) + WEAVE_FLAT_MAX_RECTS];
		uint32_t redo_count = 0;
		if (ov_in_dp) {
			for (uint32_t i = 0; i < offpanel_count && redo_count < ARRAY_SIZE(redo); i++) {
				redo[redo_count++] = offpanel[i];
			}
			for (uint32_t i = 0; i < flat_count && redo_count < ARRAY_SIZE(redo); i++) {
				redo[redo_count++] = flat[i];
			}
		}
		const bool draw = ov_in_dp ? redo_count > 0 : true;
		if (draw && weave_blend_begin(vk, mc, &blend_begun)) {
			if (!ov_acquired) {
				weave_acquire_slot(vk, cmd, ov, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				                   VK_ACCESS_SHADER_READ_BIT);
				weave_layout_barrier(vk, cmd, ov->image, VK_IMAGE_LAYOUT_GENERAL,
				                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, 0,
				                     VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
				                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
				ov->first_use = false;
				ov_acquired = true;
			}

			weave_layout_barrier(vk, cmd, MW(mc)->out_image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			                     VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
			                     VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			                     VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
			                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
			                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);

			if (!ov_in_dp) {
				vk_local2d_composite_flatten_draw(&MW(mc)->overlay_blend, vk, cmd, MW(mc)->out_fb,
				                                  MW(mc)->out_w, MW(mc)->out_h,
				                                  ov->view, //
				                                  0, 0, MW(mc)->out_w,
				                                  MW(mc)->out_h,          // dst = full window
				                                  0.0f, 0.0f, 1.0f, 1.0f, // src = whole atlas
				                                  /*unpremultiplied*/ false);
			} else {
				// The layer is output-sized (checked before it went to the DP),
				// so each rect samples it 1:1 at its own position.
				for (uint32_t i = 0; i < redo_count; i++) {
					const struct u_wl_rect_px r = redo[i];
					vk_local2d_composite_flatten_draw(
					    &MW(mc)->overlay_blend, vk, cmd, MW(mc)->out_fb, MW(mc)->out_w,
					    MW(mc)->out_h, ov->view, r.x, r.y, (uint32_t)r.w, (uint32_t)r.h,
					    (float)r.x / (float)ov->w, (float)r.y / (float)ov->h,
					    (float)r.w / (float)ov->w, (float)r.h / (float)ov->h,
					    /*unpremultiplied*/ false);
				}
			}
		}
		if (ov_acquired) {
			weave_layout_barrier(vk, cmd, ov->image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
			                     VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_SHADER_READ_BIT, 0,
			                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			                     VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
			weave_release_slot(vk, cmd, ov, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
			                   VK_ACCESS_SHADER_READ_BIT);
		}
	}

	// #2207: the woven output, everything drawn (weave, flat bands, overlay).
	if (capturing) {
		comp_multi_weave_capture_record(
		    &MW(mc)->capture, vk, cmd, COMP_MULTI_WEAVE_CAPTURE_WOVEN, MW(mc)->out_image, MW(mc)->out_w,
		    MW(mc)->out_h, WEAVE_VK_FORMAT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
	}

	// Output handed to the caller in GENERAL. A stage-B dma-buf goes to
	// VK_QUEUE_FAMILY_FOREIGN_EXT (any API / process reads it); a stage-A
	// OPAQUE_FD to VK_QUEUE_FAMILY_EXTERNAL (a same-driver Vulkan / GL peer).
	if (MW(mc)->out_is_dmabuf) {
		vk_dmabuf_cmd_release_foreign(vk, cmd, MW(mc)->out_image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		                              VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
	} else {
		weave_layout_barrier(vk, cmd, MW(mc)->out_image, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		                     VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
		                     VK_ACCESS_MEMORY_READ_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
		                     VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
		weave_ownership_barrier(vk, cmd, MW(mc)->out_image, VK_QUEUE_FAMILY_EXTERNAL, false,
		                        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_READ_BIT);
	}
	MW(mc)->out_layout = VK_IMAGE_LAYOUT_GENERAL; // #1387 d3: the one authority

	if (vk->vkEndCommandBuffer(cmd) != VK_SUCCESS) {
		return false;
	}

	// ---- Submit + completion ----
	// Stage B with SYNC_FD semaphores: the final submit signals release_sem,
	// exported right after as this frame's release sync_file, and NOTHING waits
	// here — the next submit waits this fence first (weave_wait_prev_frame).
	// Otherwise (stage A / no sync_file support) the completion is synchronous:
	// a bounded wait before the IPC reply, so returning IS the completion signal.
	const bool signal_release = want_release_fd && MW(mc)->release_sem != VK_NULL_HANDLE;
	VkSubmitInfo submit = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .waitSemaphoreCount = acquire_wait_pending ? 1u : 0u,
	    .pWaitSemaphores = &MW(mc)->acquire_sem,
	    .pWaitDstStageMask = &acquire_wait_stage,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	    .signalSemaphoreCount = signal_release ? 1u : 0u,
	    .pSignalSemaphores = &MW(mc)->release_sem,
	};
	vk_queue_lock(vk->main_queue);
	VkResult ret = vk->vkQueueSubmit(vk->main_queue->queue, 1, &submit, MW(mc)->fence);
	// Tell the DP its weave went to the GPU, and on which queue — the same
	// edge vk_native's in-process weave gives it. The DP recorded this weave
	// (into `cmd`, or its own batch when self-submitting) but this submit is
	// ours, so without this a vendor
	// late-latching hook never learns a frame is in flight and would see a
	// submit it was never told about. Same queue we submitted to, and still
	// under the queue lock: the hook may submit its own fence-carrying batch
	// on it. Only when the primary DP actually wove this frame (not mono /
	// fully off-panel, where the DP recorded nothing); a missing slot or a
	// NULL DP is a no-op in the helper.
	//
	// Behaviour-neutral today: weave_wait_prev_frame keeps at most one frame
	// in flight (depth <= 1), so a vendor latch normally has nothing queued
	// to correct. The call exists so the plumbing is right if that depth grows.
	if (ret == VK_SUCCESS && (seg_split || !skip_weave)) {
		(void)xrt_display_processor_vk_weave_submitted(dp_vk, vk->main_queue->queue);
	}
	vk_queue_unlock(vk->main_queue);
	weave_stage_mark(WST_RECORD);
	if (ret != VK_SUCCESS) {
		U_LOG_E("weave(#1699): vkQueueSubmit failed: %s", vk_result_string(ret));
		return false;
	}
	MW(mc)->fence_pending = true;

	bool synchronous = true;
	if (signal_release) {
		int release_fd = -1;
		ret = vk_semaphore_export_sync_fd(vk, MW(mc)->release_sem, &release_fd);
		if (ret == VK_SUCCESS) {
			*out_release_fd = release_fd; // -1 = already signalled, i.e. complete
			synchronous = false;
		} else if (!MW(mc)->release_fallback_warned) {
			MW(mc)->release_fallback_warned = true;
			U_LOG_W(
			    "weave(#1699): release sync_file export failed (%s) — synchronous completion from now on",
			    vk_result_string(ret));
		}
	}
	if (synchronous) {
		// The reply follows: this frame's lifted rects complete after it, on
		// lift_oth (the next submit joins them).
		if (!weave_wait_prev_frame(vk, mc, true)) {
			return false; // stays pending; the next submit re-waits it
		}
		if (signal_release) {
			// release_sem holds a signal nobody will consume, and a binary
			// semaphore must not be signalled twice: drop both semaphores and
			// stay synchronous from here on.
			weave_destroy_sync_semaphores(vk, mc);
		}
	}

	MW(mc)->fence_value++;
	// v21: the caller's present feedback names this frame by this value.
	weave_pf_record(mc);

	// #2207: a capturing submit waits its OWN fence (stage B otherwise leaves
	// it to the next submit) — without resetting it, so the next submit's
	// weave_wait_prev_frame still retires it as usual — then encodes the PNGs.
	// Diagnostic frames only; a timeout leaves the buffers to the next begin.
	if (capturing) {
		const bool done = !MW(mc)->fence_pending || vk->vkWaitForFences(vk->device, 1, &MW(mc)->fence, VK_TRUE,
		                                                                WEAVE_FENCE_TIMEOUT_NS) == VK_SUCCESS;
		if (done) {
			char what[160];
			snprintf(what, sizeof(what), "client=%s %s layout, output %ux%u",
			         MW(mc)->capture.tag[0] != 0 ? MW(mc)->capture.tag : "?",
			         nview ? "v6 N-view" : (rect_count > 0 ? "v3 batch" : "legacy"), MW(mc)->out_w,
			         MW(mc)->out_h);
			comp_multi_weave_capture_finish(&MW(mc)->capture, vk, what);
		}
	}

	// v12: this output now exists, woven for `woven`.
	MW(mc)->woven_origin = woven;
	MW(mc)->woven_origin.serial = ++MW(mc)->woven_serial;
	if (out_origin != NULL) {
		*out_origin = MW(mc)->woven_origin;
	}

	*out_width = MW(mc)->out_w;
	*out_height = MW(mc)->out_h;
	*out_fence_value = MW(mc)->fence_value;

	// Eyes flow OUT for the caller's next off-axis frame; the weave itself
	// reads the tracker DP-internally.
	U_ZERO(out_eyes);
#ifdef COMP_MULTI_WEAVE_HAVE_SEGMENTS
	// #2218 item 6: woven per screen, the base eyes are the majority screen's
	// DP's (desktop Linux reports v19 segmentCount 0, so the caller frames
	// every rect from these) — a window wholly on another screen is rendered
	// for THAT screen's viewer, not the default screen's.
	if (seg_split) {
		bool on_primary = true;
		const uint64_t eye_screen =
		    comp_weave_screens_eye_screen(comp_vk_native_segments_get_table(MW(mc)->segs), &on_primary);
		if (eye_screen != 0 && !on_primary) {
			if (!comp_vk_native_segments_get_eyes(MW(mc)->segs, eye_screen, out_eyes)) {
				// That screen's DP is not up yet (the lifecycle hysteresis):
				// no eyes this frame rather than the session screen's camera
				// (the bug class of runtime #2757).
				U_ZERO(out_eyes);
			}
			return true;
		}
		U_ZERO(out_eyes);
	}
#endif
	if (!xrt_display_processor_get_predicted_eye_positions(MW(mc)->dp, out_eyes)) {
		U_ZERO(out_eyes);
	} else {
		// The conversion core's per-DP eyes (roadmap §5.2): a lifted rect's
		// stream reads this DP's.
		comp_multi_conv_eyes_publish((uint64_t)(uintptr_t)MW(mc)->dp, out_eyes);
	}
	if (MW(mc)->win_object && MW(mc)->pub_mutex_initialized) {
		// ADR-067: the viewer of this weave, for a session that locates for
		// this window (or this screen) and weaves nothing itself.
		os_mutex_lock(&MW(mc)->pub_mutex);
		MW(mc)->pub_eyes = *out_eyes;
		os_mutex_unlock(&MW(mc)->pub_mutex);
	}

	return true;
}

/*
 *
 * The screen mask (ADR-067 §6.3, ADR-027 Decision 6).
 *
 * Every window object declares its true 3D areas with each submit. The runtime
 * unites what can be seen of them, over every client, into ONE mask per screen
 * (u_weave_screen_mask.h) and hands it to a display processor through
 * publish_local_zone_mask. What the panel does with it is the display
 * processor's business: nothing here switches a lens, and nothing here reduces
 * the mask to a yes / no for a display processor that takes one.
 *
 * "None" is a declaration too: while no window has a visible 3D area, the
 * carrier publishes an ALL-ZERO mask (a new generation, also on a screen that
 * starts empty). A clear means "back to the display mode", never "no 3D area".
 *
 * ONE writer per screen: the carrier, the oldest live window whose display
 * processor takes a mask. Every other window's instance is given no mask, and
 * one that held it (the carrier before) has it cleared once the new carrier
 * holds it (make before break), or at teardown. A window reports at
 * its own submits, on its client's thread; the carrier's instance is then
 * brought up to date from that thread when the carrier's lock is free, and
 * from the carrier's own thread at its next submit when it is not. So a mask
 * can be one submit of the carrier late, never wrong for longer while it
 * submits.
 *
 * A display processor without the mask entry gets the one adapter below: the
 * mask's "is anything 3D on this screen" as its request_display_mode vote.
 *
 * Only the system's default screen has a mask so far: a
 * window on another screen is clipped out of it.
 *
 * The implicit window never comes here.
 *
 */

//! The mask's cells are DIV x DIV panel pixels (1 = exact). Service environment.
DEBUG_GET_ONCE_NUM_OPTION(dxr_weave_mask_div, "DXR_WEAVE_MASK_DIV", 4)

static struct
{
	pthread_mutex_t lock; //!< never held while a window's lock is WAITED for
	uint64_t next_order;
	struct u_wsm_screen screen;
	//! The registered windows' states (so the carrier's can be reached).
	struct
	{
		uint64_t owner;
		struct multi_weave_linux *w;
	} states[U_WSM_MAX_ENTRIES];
} g_wmask = {.lock = PTHREAD_MUTEX_INITIALIZER};

//! The mask image + staging of one window. All queue work that may read the
//! image must be done: see weave_mask_release_in_use.
static void
weave_mask_release(struct vk_bundle *vk, struct multi_weave_linux *w)
{
	weave_release_local(vk, &w->mask_image, &w->mask_memory, &w->mask_view);
	if (w->mask_map != NULL) {
		vk->vkUnmapMemory(vk->device, w->mask_staging_memory);
		w->mask_map = NULL;
	}
	if (w->mask_staging != VK_NULL_HANDLE) {
		vk->vkDestroyBuffer(vk->device, w->mask_staging, NULL);
		w->mask_staging = VK_NULL_HANDLE;
	}
	if (w->mask_staging_memory != VK_NULL_HANDLE) {
		vk->vkFreeMemory(vk->device, w->mask_staging_memory, NULL);
		w->mask_staging_memory = VK_NULL_HANDLE;
	}
	w->mask_w = w->mask_h = 0;
}

/*!
 * Release a mask image that a display processor may still be reading. A DP may
 * record work that reads the mask view inside publish_local_zone_mask and
 * submit it on the runtime's queue in that call, collecting its fence later
 * (the Leia plug-in's "any 3D cell" reduction, displayxr-leia-plugin#706).
 * Waiting for this window's own last upload does not cover that work, so the
 * queue the DP submits on (the bundle's main queue, under the queue lock the
 * runtime and the plug-in share) is drained first. A mask image is replaced
 * only on a screen-size change and freed at teardown: both are rare, so a full
 * queue wait costs nothing.
 */
static void
weave_mask_release_in_use(struct vk_bundle *vk, struct multi_weave_linux *w)
{
	if (w->mask_image != VK_NULL_HANDLE) {
		weave_queue_wait_idle(vk);
	}
	weave_mask_release(vk, w);
}

static void
weave_mask_fini(struct vk_bundle *vk, struct multi_weave_linux *w)
{
	weave_mask_release_in_use(vk, w);
	if (w->mask_fence != VK_NULL_HANDLE) {
		vk->vkDestroyFence(vk->device, w->mask_fence, NULL);
		w->mask_fence = VK_NULL_HANDLE;
	}
	if (w->mask_pool != VK_NULL_HANDLE) {
		vk->vkDestroyCommandPool(vk->device, w->mask_pool, NULL); // frees mask_cmd
		w->mask_pool = VK_NULL_HANDLE;
		w->mask_cmd = VK_NULL_HANDLE;
	}
}

static bool
weave_mask_ensure(struct vk_bundle *vk, struct multi_weave_linux *w, uint32_t mask_w, uint32_t mask_h)
{
	if (w->mask_image != VK_NULL_HANDLE && w->mask_w == mask_w && w->mask_h == mask_h) {
		return true;
	}
	// A pool of its own: the mask can be written from another client's thread
	// (under this window's lock), and the weave's pool is the DP's too.
	if (w->mask_pool == VK_NULL_HANDLE) {
		VkCommandPoolCreateInfo pool_info = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
		    .queueFamilyIndex = vk->main_queue->family_index,
		    .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
		};
		VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		if (vk->vkCreateCommandPool(vk->device, &pool_info, NULL, &w->mask_pool) != VK_SUCCESS) {
			return false;
		}
		VkCommandBufferAllocateInfo cb_info = {
		    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
		    .commandPool = w->mask_pool,
		    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
		    .commandBufferCount = 1,
		};
		if (vk->vkAllocateCommandBuffers(vk->device, &cb_info, &w->mask_cmd) != VK_SUCCESS ||
		    vk->vkCreateFence(vk->device, &fence_info, NULL, &w->mask_fence) != VK_SUCCESS) {
			return false;
		}
	}
	// The old image (a screen-size change): the last upload was waited for, but
	// work the display processor submitted in publish_local_zone_mask may
	// still read it, so its queue drains first.
	weave_mask_release_in_use(vk, w);
	VkExtent2D extent = {.width = mask_w, .height = mask_h};
	if (vk_create_image_simple(vk, extent, VK_FORMAT_R8_UNORM,
	                           VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &w->mask_memory,
	                           &w->mask_image) != VK_SUCCESS) {
		return false;
	}
	VkImageSubresourceRange range = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1};
	if (vk_create_view(vk, w->mask_image, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8_UNORM, range, &w->mask_view) !=
	    VK_SUCCESS) {
		weave_mask_release(vk, w);
		return false;
	}
	const VkDeviceSize bytes = (VkDeviceSize)mask_w * mask_h;
	if (!vk_buffer_init(vk, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
	                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
	                    &w->mask_staging, &w->mask_staging_memory) ||
	    vk->vkMapMemory(vk->device, w->mask_staging_memory, 0, VK_WHOLE_SIZE, 0, &w->mask_map) != VK_SUCCESS) {
		w->mask_map = NULL;
		weave_mask_release(vk, w);
		return false;
	}
	w->mask_w = mask_w;
	w->mask_h = mask_h;
	w->mask_first_use = true;
	return true;
}

//! Copy the staging buffer into the mask image and wait for it (the display
//! processor's contract: SHADER_READ_ONLY_OPTIMAL, all writes completed).
static bool
weave_mask_upload(struct vk_bundle *vk, struct multi_weave_linux *w)
{
	VkCommandBuffer cmd = w->mask_cmd;
	VkCommandBufferBeginInfo begin = {
	    .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
	    .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
	};
	VkImageSubresourceRange range = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1};
	vk->vkResetCommandBuffer(cmd, 0);
	if (vk->vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS) {
		return false;
	}
	vk_cmd_image_barrier_locked(
	    vk, cmd, w->mask_image, w->mask_first_use ? 0 : VK_ACCESS_SHADER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
	    w->mask_first_use ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	    w->mask_first_use ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
	    VK_PIPELINE_STAGE_TRANSFER_BIT, range);
	VkBufferImageCopy region = {
	    .imageSubresource = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .layerCount = 1},
	    .imageExtent = {.width = w->mask_w, .height = w->mask_h, .depth = 1},
	};
	vk->vkCmdCopyBufferToImage(cmd, w->mask_staging, w->mask_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1,
	                           &region);
	vk_cmd_image_barrier_locked(vk, cmd, w->mask_image, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
	                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	                            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, range);
	if (vk->vkEndCommandBuffer(cmd) != VK_SUCCESS) {
		return false;
	}
	VkSubmitInfo submit = {
	    .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
	    .commandBufferCount = 1,
	    .pCommandBuffers = &cmd,
	};
	vk_queue_lock(vk->main_queue);
	VkResult ret = vk->vkQueueSubmit(vk->main_queue->queue, 1, &submit, w->mask_fence);
	vk_queue_unlock(vk->main_queue);
	if (ret != VK_SUCCESS) {
		return false;
	}
	ret = vk->vkWaitForFences(vk->device, 1, &w->mask_fence, VK_TRUE, WEAVE_FENCE_TIMEOUT_NS);
	if (ret != VK_SUCCESS) {
		// Still in flight: idle before the fence and the image are touched again.
		weave_queue_wait_idle(vk);
	}
	vk->vkResetFences(vk->device, 1, &w->mask_fence);
	w->mask_first_use = false;
	return ret == VK_SUCCESS;
}

/*!
 * The screen the mask covers, in device pixels: the panel's desktop mode, else
 * (a service without a desktop) the panel's own pixel size.
 */
static bool
weave_mask_screen_size(const struct multi_compositor *mc,
                       const struct u_weave_panel_frame *panel,
                       uint32_t *out_w,
                       uint32_t *out_h)
{
	const struct xrt_system_compositor_info *info = &mc->msc->base.info;
	*out_w = panel->native_w > 0 ? (uint32_t)panel->native_w : info->display_pixel_width;
	*out_h = panel->native_h > 0 ? (uint32_t)panel->native_h : info->display_pixel_height;
	return *out_w > 0 && *out_h > 0;
}

static bool
weave_mask_dp_takes_mask(struct xrt_display_processor *dp)
{
	return dp != NULL && XRT_DP_HAS_SLOT(dp, publish_local_zone_mask) && dp->publish_local_zone_mask != NULL;
}

/*!
 * The screen's carrier holds a mask now, or no window there could take one
 * (none elected, gone, no display processor yet): a former carrier may then
 * clear without leaving the panel with no mask in between. g_wmask.lock held;
 * the mask fields are only written under it.
 */
static bool
weave_mask_carrier_holds_locked(const struct u_wsm_screen *s)
{
	if (s->carrier == 0) {
		return true;
	}
	for (uint32_t i = 0; i < U_WSM_MAX_ENTRIES; i++) {
		if (g_wmask.states[i].owner != s->carrier) {
			continue;
		}
		const struct multi_weave_linux *c = g_wmask.states[i].w;
		if (c == NULL || c->dp == NULL || !c->engine_initialized || !weave_mask_dp_takes_mask(c->dp)) {
			return true;
		}
		// Held, or this generation was tried and refused (waiting would then
		// keep the old instance's mask for good).
		return c->mask_published || c->mask_published_seq == s->seq;
	}
	return true;
}

/*!
 * Bring ONE window's display processor up to date with the screen's mask.
 * g_wmask.lock and @p w's lock are held; @p w may be another client's window.
 *
 * The carrier publishes every generation of the mask, an all-zero one too: an
 * empty mask is the true "no 3D area on this screen", and the display
 * processor alone decides what the panel does with it. A clear means "back to
 * the display mode" and goes only to an instance that is no longer the carrier
 * (after the carrier holds the mask) and at teardown (weave_mask_report).
 */
static void
weave_mask_sync_locked(struct vk_bundle *vk, struct multi_weave_linux *w, const struct u_weave_panel_frame *panel)
{
	struct u_wsm_screen *s = &g_wmask.screen;
	if (w->dp == NULL || !w->engine_initialized) {
		return;
	}
	if (!weave_mask_dp_takes_mask(w->dp)) {
		// THE adapter for a display processor without a mask entry: the whole
		// screen's "is anything 3D" as this instance's vote. Edges only.
		const uint8_t want = s->any ? 2 : 1;
		if (w->mask_vote != want) {
			w->mask_vote = want;
			const bool accepted = xrt_display_processor_request_display_mode(w->dp, s->any);
			U_LOG_W(
			    "weave(v27) window %u: this display processor takes no 3D-area mask; the screen's mask "
			    "(%s) was given to it as a display-mode request for %s (%s)",
			    w->win_id, s->any ? "some area is 3D" : "no area is 3D", s->any ? "3D" : "2D",
			    accepted ? "accepted" : "not accepted, or it has no such entry");
		}
		return;
	}
	const bool is_carrier = s->carrier == w->win_order;
	const struct u_wsm_sync_facts facts = {
	    .is_carrier = is_carrier,
	    .have_mask = s->mask != NULL,
	    .any = s->any,
	    .seq = s->seq,
	    .published = w->mask_published,
	    .published_seq = w->mask_published_seq,
	    .carrier_holds_mask = is_carrier || weave_mask_carrier_holds_locked(s),
	};
	const enum u_wsm_sync_action action = u_wsm_sync_decide(&facts);
	if (action == U_WSM_SYNC_NOTHING) {
		return;
	}
	if (action == U_WSM_SYNC_CLEAR) {
		// Not the writer (any more), or no screen: this instance holds no mask.
		(void)xrt_display_processor_clear_local_zone_mask(w->dp);
		w->mask_published = false;
		w->mask_published_seq = 0;
		U_LOG_I(
		    "weave(v27) window %u: 3D-area mask cleared on its display processor, back to the display "
		    "mode (%s)",
		    w->win_id,
		    s->mask == NULL ? "the screen has no size" : "another window writes the screen's mask now");
		return;
	}
	if (!weave_mask_ensure(vk, w, s->mask_w, s->mask_h)) {
		U_LOG_E("weave(v27) window %u: could not create the %ux%u mask image", w->win_id, s->mask_w, s->mask_h);
		return;
	}
	// All zero for PUBLISH_EMPTY: the screen raster writes every byte.
	memcpy(w->mask_map, s->mask, (size_t)s->mask_w * s->mask_h);
	if (!weave_mask_upload(vk, w)) {
		U_LOG_E("weave(v27) window %u: the mask upload failed", w->win_id);
		return;
	}
	const bool empty = action == U_WSM_SYNC_PUBLISH_EMPTY;
	// The mask covers the whole screen: its anchor is the screen's own rect.
	const bool ok =
	    xrt_display_processor_publish_local_zone_mask(w->dp, w->mask_view, s->mask_w, s->mask_h, panel->screen_left,
	                                                  panel->screen_top, s->screen_w, s->screen_h, s->seq);
	// The first publish of an instance and every change between "some 3D area"
	// and "none" are lifecycle events; a drag republishes every frame.
	const bool edge = !w->mask_logged || empty != w->mask_published_empty;
	w->mask_published = ok;
	w->mask_published_seq = s->seq;
	w->mask_published_empty = empty;
	U_LOG_IFL((edge ? U_LOGGING_WARN : U_LOGGING_INFO), u_log_get_global_level(),
	          "weave(v27) window %u writes the screen's 3D-area mask: %ux%u cells for a %ux%u screen, %s, "
	          "generation %" PRIu64 ", hash %016" PRIx64 " (%s)",
	          w->win_id, s->mask_w, s->mask_h, s->screen_w, s->screen_h,
	          empty ? "EMPTY (no 3D area on the screen)" : "some area is 3D", s->seq, s->hash,
	          ok ? "published" : "the display processor did not take it");
	w->mask_logged = true;
}

/*!
 * Tell a window-object SESSION the hardware 2D/3D state of its screen, as any
 * session is told: one event per session and change, never one per window.
 * Information only: a window object has no display-mode wish, the areas its
 * windows declare stay declared whatever the panel does, and the display
 * processor decides the panel's state from all areas on it (and from a user
 * who chose 2D). So this is what the display processor says the panel does
 * now (weave_mask_report reads it, a few times a second), and only for one
 * that cannot say, what the screen's mask asks for. Every session starts from
 * 3D. A read is told only once the next read agrees (u_weave_hw_confirm).
 * (The other sender, weave_apply_display_mode_locked, answers a session's
 * own mode request; a window-object session makes none, so the two never both
 * speak to one session.) On the client's own thread.
 */
static void
weave_windows_hw_event(struct multi_compositor *mc, bool screen_3d)
{
	struct multi_weave_linux_windows *ww = mc->weave_windows;
	if (ww == NULL) {
		return;
	}
	const uint8_t now = screen_3d ? 2 : 1;
	const uint8_t before = ww->hw_event_state == 0 ? 2 : ww->hw_event_state;
	ww->hw_event_state = now;
	if (before == now) {
		return;
	}
	union xrt_session_event xse = {0};
	xse.hardware_display_state_change.type = XRT_SESSION_EVENT_HARDWARE_DISPLAY_STATE_CHANGE;
	xse.hardware_display_state_change.hardware_display_3d = screen_3d;
	const xrt_result_t xret = multi_compositor_push_event(mc, &xse);
	// Human-rate: the screen's last 3D area went, or its first one came.
	U_LOG_W("weave(v27): hardware %s -> %s told to this window-object session once; %s", before == 2 ? "3D" : "2D",
	        screen_3d ? "3D" : "2D", xret == XRT_SUCCESS ? "event queued" : "the event could not be queued");
}

/*!
 * Read what the panel does and tell the session when a read confirms a change.
 * @p w is a window object of @p mc, its lock held; ww->hw_lock held. Called on
 * a submit (weave_mask_report) and by the follow thread (@p from_follow) when
 * the client rests.
 *
 * The display processor's own answer when it has one (this window's instance;
 * the lens is the screen's), read at most every 250 ms and on every change of
 * the mask's "any". Else the mask. A read is told only when the next read, a
 * quarter of a second or more later, agrees (u_weave_hw_confirm): no
 * 3D -> 2D -> 3D pair at bring-up while the lens is still coming up, and a
 * real 2D is told 250 ms later. Without a read, the mask is the runtime's own
 * fact and is told at once.
 *
 * After a change of the mask's "any", and while a candidate waits, the reads
 * go on without a submit (u_weave_hw_followup_due, #3194): the follow thread is
 * woken whenever that changes when the next read is due.
 */
static void
weave_windows_hw_read_locked(
    struct multi_compositor *mc, struct multi_weave_linux *w, bool mask_3d, int64_t now_ns, bool from_follow)
{
	struct multi_weave_linux_windows *ww = mc->weave_windows;
	bool panel_3d = mask_3d;
	const bool mask_changed = ww->hw_read_mask_3d != mask_3d || ww->hw_read_ns == 0;
	if (w->dp != NULL && w->engine_initialized &&
	    (now_ns - ww->hw_read_ns > U_WEAVE_HW_CONFIRM_NS || mask_changed ||
	     (from_follow && now_ns - ww->hw_read_ns >= U_WEAVE_HW_CONFIRM_NS))) {
		if (mask_changed) {
			ww->hw_follow_until_ns = now_ns + U_WEAVE_HW_FOLLOW_NS;
		}
		ww->hw_read_ns = now_ns;
		ww->hw_read_mask_3d = mask_3d;
		ww->hw_read_valid = xrt_display_processor_get_hardware_3d_state(w->dp, &panel_3d);
		ww->hw_read_3d = panel_3d;
		if (ww->hw_read_valid) {
			if (u_weave_hw_confirm(ww->hw_event_state, &ww->hw_pending, &ww->hw_pending_ns, panel_3d,
			                       now_ns, U_WEAVE_HW_CONFIRM_NS)) {
				weave_windows_hw_event(mc, panel_3d);
			}
		}
		if (ww->hw_thread_running) {
			os_cond_signal(&ww->hw_cond); // the next read's time may have moved
		}
	}
	if (!ww->hw_read_valid) {
		ww->hw_pending = 0;
		ww->hw_follow_until_ns = 0;
		weave_windows_hw_event(mc, mask_3d);
	}
}

/*!
 * Is @p w one of @p ww's window objects? An address test only: @p w is not
 * read. With g_wmask.lock held a registered window is alive.
 */
static bool
weave_windows_owns(const struct multi_weave_linux_windows *ww, const struct multi_weave_linux *w)
{
	for (uint32_t i = 0; i < XRT_WEAVE_MAX_WINDOWS; i++) {
		if (&ww->win[i].st == w) {
			return true;
		}
	}
	return false;
}

enum weave_hw_follow_result
{
	WEAVE_HW_FOLLOW_READ, //!< read (or no longer due)
	WEAVE_HW_FOLLOW_BUSY, //!< every window that could read is in a submit
	WEAVE_HW_FOLLOW_NONE, //!< no window of the session can read
};

/*!
 * The follow thread's read: a window object of @p mc that has a display
 * processor and whose lock is free reads the panel. Locks as the submit path
 * takes them: g_wmask.lock, then the window's lock (TRY only, as
 * weave_mask_report does for other windows: under g_wmask.lock a registered
 * window is alive, and its teardown waits for its lock before it leaves the
 * table), then hw_lock. The display processor is called under the window's
 * lock, as on a submit.
 */
static enum weave_hw_follow_result
weave_windows_hw_follow_read(struct multi_compositor *mc)
{
	struct multi_weave_linux_windows *ww = mc->weave_windows;
	struct multi_weave_linux *o = NULL;
	bool busy = false;
	pthread_mutex_lock(&g_wmask.lock);
	for (uint32_t i = 0; i < U_WSM_MAX_ENTRIES && o == NULL; i++) {
		struct multi_weave_linux *c = g_wmask.states[i].w;
		if (g_wmask.states[i].owner == 0 || c == NULL || !weave_windows_owns(ww, c)) {
			continue;
		}
		if (os_mutex_trylock(&c->mutex) != 0) {
			busy = true; // its submit reads itself, when due
			continue;
		}
		if (c->win_object && c->dp != NULL && c->engine_initialized) {
			o = c;
		} else {
			os_mutex_unlock(&c->mutex);
		}
	}
	const bool mask_3d = g_wmask.screen.any;
	pthread_mutex_unlock(&g_wmask.lock);
	if (o == NULL) {
		return busy ? WEAVE_HW_FOLLOW_BUSY : WEAVE_HW_FOLLOW_NONE;
	}
	const int64_t now_ns = os_monotonic_get_ns();
	os_mutex_lock(&ww->hw_lock);
	const int64_t due = u_weave_hw_followup_due(ww->hw_pending, ww->hw_pending_ns, ww->hw_read_ns,
	                                            ww->hw_follow_until_ns, U_WEAVE_HW_CONFIRM_NS);
	if (due != 0 && now_ns >= due) {
		weave_windows_hw_read_locked(mc, o, mask_3d, now_ns, true);
	}
	os_mutex_unlock(&ww->hw_lock);
	os_mutex_unlock(&o->mutex);
	return WEAVE_HW_FOLLOW_READ;
}

/*!
 * The follow-up read, as a ONE-SHOT (#3194): started when a read leaves one due
 * (u_weave_hw_followup_due), it sleeps until then, takes it, and exits as soon
 * as nothing more is due: a quarter to two and a quarter seconds after the
 * mask's last change, or once a pending candidate is confirmed or dropped. A
 * client that keeps submitting reads on its own and moves the due time on.
 * No thread exists while nothing is due.
 *
 * Why not a thread that already waits: this engine has none that wakes without
 * the client. The client's wait thread (comp_multi_compositor.c) sleeps until a
 * layer commit, which a present-owner never makes; the system compositor's
 * render loop runs only while a native session is up, holds render_lock over
 * every client's frame (a display processor call there would stall them all),
 * and would cost a check per frame for every client; the lift and bring-up
 * threads exist only for a lift / a display processor creation.
 */
static void *
weave_windows_hw_follow_thread(void *ptr)
{
	struct multi_compositor *mc = (struct multi_compositor *)ptr;
	struct multi_weave_linux_windows *ww = mc->weave_windows;
	os_mutex_lock(&ww->hw_lock);
	while (!ww->hw_thread_stop) {
		const int64_t due = u_weave_hw_followup_due(ww->hw_pending, ww->hw_pending_ns, ww->hw_read_ns,
		                                            ww->hw_follow_until_ns, U_WEAVE_HW_CONFIRM_NS);
		const int64_t now_ns = os_monotonic_get_ns();
		if (due == 0) {
			break; // nothing more to read: the next read that leaves one due starts a new one
		}
		if (now_ns < due) {
			(void)os_cond_wait_timeout_ns(&ww->hw_cond, &ww->hw_lock, (uint64_t)(due - now_ns));
			continue;
		}
		os_mutex_unlock(&ww->hw_lock);
		const enum weave_hw_follow_result r = weave_windows_hw_follow_read(mc);
		os_mutex_lock(&ww->hw_lock);
		if (r == WEAVE_HW_FOLLOW_NONE) {
			// Nothing can read: stop following. The next submit reads again.
			ww->hw_pending = 0;
			ww->hw_follow_until_ns = 0;
		} else if (r == WEAVE_HW_FOLLOW_BUSY && !ww->hw_thread_stop) {
			(void)os_cond_wait_timeout_ns(&ww->hw_cond, &ww->hw_lock, 10 * U_TIME_1MS_IN_NS);
		}
	}
	ww->hw_thread_running = false; // under hw_lock: a read after this starts a new one
	os_mutex_unlock(&ww->hw_lock);
	return NULL;
}

//! The follow-up's locks, once per session (on the client's thread).
static bool
weave_windows_hw_sync_ensure(struct multi_weave_linux_windows *ww)
{
	if (ww->hw_sync_initialized) {
		return true;
	}
	if (os_mutex_init(&ww->hw_lock) != 0) {
		return false;
	}
	if (os_cond_init(&ww->hw_cond) != 0) {
		os_mutex_destroy(&ww->hw_lock);
		return false;
	}
	ww->hw_sync_initialized = true;
	return true;
}

/*!
 * After a read on the client's thread (hw_lock NOT held): start the one-shot
 * when a follow-up read is due and none runs. A finished one is joined first
 * (it has already left its loop, so this does not wait on it).
 */
static void
weave_windows_hw_follow_arm(struct multi_compositor *mc)
{
	struct multi_weave_linux_windows *ww = mc->weave_windows;
	os_mutex_lock(&ww->hw_lock);
	const int64_t due = u_weave_hw_followup_due(ww->hw_pending, ww->hw_pending_ns, ww->hw_read_ns,
	                                            ww->hw_follow_until_ns, U_WEAVE_HW_CONFIRM_NS);
	const bool need = due != 0 && !ww->hw_thread_running && !ww->hw_thread_stop;
	const bool join = need && ww->hw_thread_started;
	os_mutex_unlock(&ww->hw_lock);
	if (!need) {
		return;
	}
	if (join) {
		pthread_join(ww->hw_thread, NULL);
		ww->hw_thread_started = false; // only this thread and fini touch it
	}
	os_mutex_lock(&ww->hw_lock);
	bool started = false;
	if (!ww->hw_thread_running) {
		started = pthread_create(&ww->hw_thread, NULL, weave_windows_hw_follow_thread, mc) == 0;
		ww->hw_thread_running = started;
		ww->hw_thread_started = started;
	}
	os_mutex_unlock(&ww->hw_lock);
	if (!started && !ww->hw_create_failed_logged) {
		ww->hw_create_failed_logged = true;
		U_LOG_W(
		    "weave(v27): no follow-up thread for the panel's 2D/3D state; a change is told on a submit only");
	}
}

//! Stop and join the follow-up, then free its locks (session end).
static void
weave_windows_hw_follow_stop(struct multi_weave_linux_windows *ww)
{
	if (ww == NULL || !ww->hw_sync_initialized) {
		return;
	}
	os_mutex_lock(&ww->hw_lock);
	ww->hw_thread_stop = true;
	os_cond_signal(&ww->hw_cond);
	os_mutex_unlock(&ww->hw_lock);
	if (ww->hw_thread_started) {
		pthread_join(ww->hw_thread, NULL);
		ww->hw_thread_started = false;
	}
	os_cond_destroy(&ww->hw_cond);
	os_mutex_destroy(&ww->hw_lock);
	ww->hw_sync_initialized = false;
}

/*!
 * Window @p w (its lock held, on its client's thread) reports what it declares
 * now; @p contribution NULL = nothing (hidden, empty, destroyed). Then every
 * display processor the change concerns is brought up to date: this window's,
 * and any other whose lock is free.
 */
static void
weave_mask_report(struct vk_bundle *vk,
                  struct multi_compositor *mc,
                  struct multi_weave_linux *w,
                  const struct u_wsm_window *contribution,
                  bool forget)
{
	const struct u_weave_panel_frame panel = weave_panel_frame(mc);
	const int64_t now_ns = os_monotonic_get_ns();
	uint32_t div = (uint32_t)debug_get_num_option_dxr_weave_mask_div();
	div = div < 1 ? 1 : (div > 64 ? 64 : div);
	static const struct u_wsm_window nothing = {0};

	pthread_mutex_lock(&g_wmask.lock);
	struct u_wsm_screen *s = &g_wmask.screen;
	uint32_t screen_w = 0, screen_h = 0;
	if (weave_mask_screen_size(mc, &panel, &screen_w, &screen_h)) {
		(void)u_wsm_screen_set_size(s, screen_w, screen_h, div);
	}
	uint32_t slot = U_WSM_MAX_ENTRIES;
	for (uint32_t i = 0; i < U_WSM_MAX_ENTRIES; i++) {
		if (g_wmask.states[i].owner == w->win_order) {
			slot = i;
			break;
		}
		if (slot == U_WSM_MAX_ENTRIES && g_wmask.states[i].owner == 0) {
			slot = i;
		}
	}
	if (forget) {
		u_wsm_screen_remove(s, w->win_order);
		if (slot < U_WSM_MAX_ENTRIES && g_wmask.states[slot].owner == w->win_order) {
			g_wmask.states[slot].owner = 0;
			g_wmask.states[slot].w = NULL;
		}
	} else if (slot < U_WSM_MAX_ENTRIES &&
	           u_wsm_screen_set(s, w->win_order, contribution != NULL ? contribution : &nothing,
	                            weave_mask_dp_takes_mask(w->dp), now_ns)) {
		g_wmask.states[slot].owner = w->win_order;
		g_wmask.states[slot].w = w;
	}
	(void)u_wsm_screen_elect(s, now_ns, INT64_MAX);

	if (vk != NULL) {
		// The carrier first, then everyone else: a carrier change publishes on
		// the new carrier before the old one clears (make before break; the
		// old one also waits in weave_mask_sync_locked until the new one holds
		// the mask, should the new one's lock be busy now).
		for (int pass = 0; pass < 2; pass++) {
			if (!forget && (s->carrier == w->win_order) == (pass == 0)) {
				weave_mask_sync_locked(vk, w, &panel);
			}
			for (uint32_t i = 0; i < U_WSM_MAX_ENTRIES; i++) {
				struct multi_weave_linux *o = g_wmask.states[i].w;
				if (g_wmask.states[i].owner == 0 || o == NULL || o == w) {
					continue;
				}
				const bool carrier = s->carrier == o->win_order;
				if (carrier != (pass == 0)) {
					continue;
				}
				// Unlocked hints (a wrong one costs a try, or one submit of
				// delay). The carrier is stale on any new generation, an
				// empty one too; another instance while it holds a mask.
				const bool stale =
				    weave_mask_dp_takes_mask(o->dp)
				        ? (carrier ? (!o->mask_published || o->mask_published_seq != s->seq)
				                   : o->mask_published)
				        : o->mask_vote != (s->any ? 2 : 1);
				// TRY only: its client may be in a submit, and it then syncs
				// itself. Registered = alive: a window leaves this table,
				// under this lock, before its state is torn down.
				if (stale && os_mutex_trylock(&o->mutex) == 0) {
					weave_mask_sync_locked(vk, o, &panel);
					os_mutex_unlock(&o->mutex);
				}
			}
		}
		// Leaving (teardown), after the next writer has the mask where its lock
		// was free: this instance holds none any more, back to the display mode.
		if (forget && w->dp != NULL && w->mask_published) {
			(void)xrt_display_processor_clear_local_zone_mask(w->dp);
			w->mask_published = false;
			w->mask_published_seq = 0;
		}
	}
	const bool mask_3d = s->any;
	pthread_mutex_unlock(&g_wmask.lock);
	if (!forget && w->win_object && mc->weave_windows != NULL) {
		// What the panel does (weave_windows_hw_read_locked). A one-shot
		// takes the reads that come due when the client rests.
		struct multi_weave_linux_windows *ww = mc->weave_windows;
		const bool locked = weave_windows_hw_sync_ensure(ww); // else no follow-up either
		if (locked) {
			os_mutex_lock(&ww->hw_lock);
		}
		weave_windows_hw_read_locked(mc, w, mask_3d, now_ns, false);
		if (locked) {
			os_mutex_unlock(&ww->hw_lock);
			weave_windows_hw_follow_arm(mc);
		}
	}
}

/*!
 * What the desktop shell says can be seen of window @p w: fills
 * @p out->visible_known / visible. Not known (no publisher, an old one, no or
 * several windows with this token, a window on another monitor than the
 * panel) = wholly visible.
 *
 * @return false when the window is MISSING: the shell listed it and does not
 *         now. That is not "gone": an extension reload, a screen lock and an
 *         unmap all take an entry away and bring it back, so the window is
 *         hidden (nothing of it is woven) until it is listed again. On native
 *         Wayland nothing tells this engine that a window is gone for good;
 *         the app destroys its window object when it closes the window.
 */
static bool
weave_window_visibility(struct multi_compositor *mc,
                        struct multi_weave_linux *w,
                        const struct u_weave_panel_frame *panel,
                        struct u_wsm_window *out)
{
	out->visible_known = false;
	out->visible_count = 0;
	struct multi_weave_linux_windows *ww = mc->weave_windows;
	struct u_wl_window_entry entry;
	uint64_t generation = 0;
	uint8_t source = 1; // 1 = no list
	const enum u_wl_window_match match =
	    u_wl_window_list_source_find(ww->pids, ww->pid_count, w->window_id, &entry, &generation);
	if (generation != 0) {
		source = match == U_WL_WINDOW_MATCH_AMBIGUOUS ? 3 : 2; // 2 = not listed
		if (u_wl_window_missing(true, match, w->win_was_listed)) {
			source = 7; // it was listed and is not now: hidden until it is again
		}
	}
	if (match == U_WL_WINDOW_MATCH_ONE) {
		w->win_was_listed = true;
		source = 4; // listed, visible parts not known
		// The rects are relative to the window's monitor: usable only when
		// that monitor is the panel.
		uint32_t screen_w = 0, screen_h = 0;
		const bool on_panel = weave_mask_screen_size(mc, panel, &screen_w, &screen_h) &&
		                      entry.monitor_w == screen_w && entry.monitor_h == screen_h;
		if (entry.visible_known && on_panel) {
			source = 5;
			out->visible_known = true;
			out->visible_count = entry.visible_count;
			for (uint32_t i = 0; i < entry.visible_count && i < U_WSM_MAX_VISIBLE; i++) {
				out->visible[i] = (struct u_wsm_rect){entry.visible[i].x, entry.visible[i].y,
				                                      entry.visible[i].w, entry.visible[i].h};
			}
		} else if (entry.visible_known) {
			source = 6; // on another monitor
		}
	}
	if (source != w->win_visibility_source) {
		w->win_visibility_source = source;
		static const char *const names[] = {
		    "",
		    "the desktop shell publishes no window list: the window counts as wholly visible",
		    "the desktop shell lists no window of this client with this token: wholly visible",
		    "several windows of this client carry this token: none is taken, wholly visible",
		    "the desktop shell lists it without its visible parts (an older publisher): wholly visible",
		    "the desktop shell reports its visible parts",
		    "it is on another monitor than the panel: not clipped here",
		    "the desktop shell listed it and does not now: hidden until it is listed again",
		};
		U_LOG_W("weave(v27) window %u (handle 0x%" PRIx64 "): %s", w->win_id, w->window_id, names[source]);
	}
	return source != 7;
}

//! Window px -> panel px.
static struct u_wsm_rect
weave_window_rect_on_panel(int32_t x, int32_t y, uint32_t rw, uint32_t rh, int32_t origin_x, int32_t origin_y)
{
	const struct u_wsm_rect r = {
	    .x = x + origin_x,
	    .y = y + origin_y,
	    .w = rw > (uint32_t)INT32_MAX ? INT32_MAX : (int32_t)rw,
	    .h = rh > (uint32_t)INT32_MAX ? INT32_MAX : (int32_t)rh,
	};
	return r;
}

//! A window object's state, with one WARN per change (human-rate: a window
//! was covered, closed, moved to another screen, or its engine came up).
static void
weave_window_set_state(struct multi_weave_linux *w, uint32_t state)
{
	w->win_state = state;
	if (state != XRT_WEAVE_WINDOW_STATE_NONE && w->pub_mutex_initialized) {
		// For another session's locate (comp_multi_weave_window_get_eyes).
		os_mutex_lock(&w->pub_mutex);
		w->pub_woven = state == XRT_WEAVE_WINDOW_STATE_WOVEN;
		os_mutex_unlock(&w->pub_mutex);
	}
	if (state == XRT_WEAVE_WINDOW_STATE_NONE || (uint8_t)state == w->win_state_logged) {
		return;
	}
	w->win_state_logged = (uint8_t)state;
	static const char *const names[] = {
	    "",
	    "WOVEN",
	    "FLAT_HIDDEN (nothing of it can be seen, or the desktop shell does not list it now)",
	    "FLAT_NO_SCREEN (it is on no screen this engine weaves for it)",
	    "FLAT_NOT_READY (its display processor is still being created)",
	    "FLAT_BUDGET",
	    "FLAT_GONE",
	    "FLAT_EMPTY (it declared no 3D area)",
	    "FLAT_DISPLAY_2D (the user or a workspace controller holds the display in 2D)",
	};
	U_LOG_W("weave(v27) window %u (handle 0x%" PRIx64 "): state %s", w->win_id, w->window_id,
	        (size_t)state < ARRAY_SIZE(names) ? names[state] : "?");
}

/*!
 * Is the window wholly off the screen this engine weaves on (the session
 * screen, the only one with a mask)? Not known (no geometry yet, no screen
 * size) = no. The same panel-relative origin and screen size the mask uses.
 */
static bool
weave_window_off_screen(struct multi_compositor *mc,
                        struct multi_weave_linux *w,
                        const struct u_weave_panel_frame *panel)
{
	uint32_t screen_w = 0, screen_h = 0;
	if (!w->have_geometry || w->win_w == 0 || w->win_h == 0 ||
	    !weave_mask_screen_size(mc, panel, &screen_w, &screen_h)) {
		return false;
	}
	int32_t ox = 0, oy = 0;
	(void)weave_panel_relative_origin_in(mc, panel, &ox, &oy);
	const int64_t x0 = ox, y0 = oy, x1 = (int64_t)ox + w->win_w, y1 = (int64_t)oy + w->win_h;
	return x1 <= 0 || y1 <= 0 || x0 >= (int64_t)screen_w || y0 >= (int64_t)screen_h;
}

//! Start a window object's bring-up thread (defined with the thread, below).
static void
weave_window_bringup_start(struct multi_compositor *mc, struct multi_weave_linux *w);

/*!
 * Before a window object's submit (its lock held): can the window be woven at
 * all? false = no, and its state says why (the submit is then refused without
 * touching its output, and the app is told to draw the window flat). The more
 * lasting reason wins (u_weave_window_gate): on no screen, hidden, display held
 * in 2D, not ready. FLAT_GONE is never reported here: on native Wayland a
 * window that leaves the shell's list may come back (it is hidden), and for an
 * X11 window this engine has no source that says it is gone.
 *
 * The display is held in 2D (FLAT_DISPLAY_2D, ADR-067 R3) by the runtime's own
 * policy only: the 2D mode the user chose with the 2D/3D key, or a workspace
 * controller's 2D request (u_weave_display_held_2d). Never the display
 * processor's read-back: a display processor that keeps its lens off for its
 * own reasons gets both views and the true areas, as always, and gives the flat
 * picture itself. While held, the window's areas leave the screen's mask; the
 * first submit after the hold ends weaves again and puts them back.
 */
static bool
weave_window_pre_submit(struct vk_bundle *vk, struct multi_compositor *mc)
{
	struct multi_weave_linux *w = MW(mc);
	if (!w->win_object) {
		return true;
	}
	w->win_state = XRT_WEAVE_WINDOW_STATE_NONE;
	const struct u_weave_panel_frame panel = weave_panel_frame(mc);
	struct u_wsm_window probe; // only the visible part is read below
	probe.visible_known = false;
	probe.visible_count = 0;
	const bool listed = weave_window_visibility(mc, w, &panel, &probe);
	// A window on another screen is not woven by this engine yet: it has one
	// mask and one writer, for the session screen. Flat, never a weave with the
	// session screen's phase on a panel it was not made for.
	const bool no_screen = weave_window_off_screen(mc, w, &panel);
	const bool hidden = !listed || (probe.visible_known && probe.visible_count == 0);
	int controller_wish = -1;
#ifdef COMP_MULTI_SHARED_SURFACE
	controller_wish = mc->msc->shared_hw_3d_controller_wish;
#endif
	const bool display_2d = u_weave_display_held_2d(mc->msc->user_display_2d != 0, controller_wish);
	// A window gets its display processor at its first submit that could be
	// woven, never at its create: a window object that is only located for
	// (the weave is another session's) costs a table entry.
	if (!no_screen && !hidden && !display_2d && !w->engine_initialized && !w->engine_failed && !w->bringup_tried) {
		w->bringup_tried = true;
		weave_window_bringup_start(mc, w);
	}
	// Its engine is being brought up on a thread of its own.
	const bool not_ready = !w->engine_initialized && w->bringup_busy;
	const enum xrt_weave_window_state_kind flat = u_weave_window_gate(no_screen, hidden, display_2d, not_ready);
	if (flat == XRT_WEAVE_WINDOW_STATE_NONE) {
		return true;
	}
	weave_window_set_state(w, flat);
	if (flat != XRT_WEAVE_WINDOW_STATE_FLAT_NOT_READY) {
		// Its areas leave the screen's mask, nothing is woven. (A window not
		// ready yet was in no mask, so there is nothing to take out.)
		weave_mask_report(vk, mc, w, NULL, false);
	}
	return false;
}

/*!
 * After a window object's submit that wove (its lock held): report the areas
 * it declared.
 */
static void
weave_window_post_submit(struct vk_bundle *vk,
                         struct multi_compositor *mc,
                         int32_t rect_x,
                         int32_t rect_y,
                         uint32_t rect_w,
                         uint32_t rect_h,
                         uint32_t rect_count,
                         const struct xrt_rect *rects,
                         uint32_t flat_rect_count,
                         const struct xrt_rect *flat_rects)
{
	struct multi_weave_linux *w = MW(mc);
	if (!w->win_object) {
		return;
	}
	weave_window_set_state(w, XRT_WEAVE_WINDOW_STATE_WOVEN);
	struct u_wsm_window contribution;
	struct u_wsm_window *c = &contribution;
	c->area_count = 0;
	c->flat_count = 0;
	const struct u_weave_panel_frame panel = weave_panel_frame(mc);
	int32_t ox = 0, oy = 0;
	if (w->have_geometry) {
		(void)weave_panel_relative_origin_in(mc, &panel, &ox, &oy);
	}
	// The declared 3D areas: the submit's rects (xrt_offset names its fields
	// w/h; they hold x/y), else its one rect, else the whole window.
	if (rect_count > 0 && rects != NULL) {
		for (uint32_t i = 0; i < rect_count && c->area_count < U_WSM_MAX_AREAS; i++) {
			c->areas[c->area_count++] = weave_window_rect_on_panel(rects[i].offset.w, rects[i].offset.h,
			                                                       (uint32_t)rects[i].extent.w,
			                                                       (uint32_t)rects[i].extent.h, ox, oy);
		}
	} else if (rect_w > 0 && rect_h > 0) {
		c->areas[c->area_count++] = weave_window_rect_on_panel(rect_x, rect_y, rect_w, rect_h, ox, oy);
	} else if (w->have_geometry) {
		c->areas[c->area_count++] = weave_window_rect_on_panel(0, 0, w->win_w, w->win_h, ox, oy);
	}
	// The 2D areas inside them: the submit's flat rects (window px) and the
	// sticky latch (the space of the window origin).
	for (uint32_t i = 0; flat_rects != NULL && i < flat_rect_count && c->flat_count < U_WSM_MAX_FLAT; i++) {
		c->flat[c->flat_count++] = weave_window_rect_on_panel(flat_rects[i].offset.w, flat_rects[i].offset.h,
		                                                      (uint32_t)flat_rects[i].extent.w,
		                                                      (uint32_t)flat_rects[i].extent.h, ox, oy);
	}
	for (uint32_t i = 0; w->have_geometry && i < w->screen_flat_rect_count && c->flat_count < U_WSM_MAX_FLAT; i++) {
		const struct xrt_rect *r = &w->screen_flat_rects[i];
		c->flat[c->flat_count++] =
		    weave_window_rect_on_panel(r->offset.w - w->win_x, r->offset.h - w->win_y, (uint32_t)r->extent.w,
		                               (uint32_t)r->extent.h, ox, oy);
	}
	(void)weave_window_visibility(mc, w, &panel, c);
	weave_mask_report(vk, mc, w, c, false);
}

/*
 *
 * Public entry points (called from ipc_server_handler.c).
 *
 */

bool
comp_multi_weave_bind_window(struct xrt_compositor *xc, uint64_t window_id)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || weave_unnamed_call_refused(mc, "a window bind")) {
		return false;
	}
	if (MW(mc)->win_object) {
		return true; // a window object keeps the handle it was created with
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	// Recorded only: an XID (X11) or 0 (Wayland, where a client cannot name
	// its window to another process). The service creates no window and never
	// derives geometry from it — that arrives through set_window_geometry.
	const bool first = !MW(mc)->window_bound;
	const bool changed = first || MW(mc)->window_id != window_id;
	MW(mc)->window_bound = true;
	MW(mc)->window_id = window_id;
	os_mutex_unlock(&MW(mc)->mutex);
	// A present-owner re-binds on every move — every frame of a drag under v12
	// move sync — so this must not be a per-frame WARN: one WARN for the
	// session's first bind, INFO when the id changes, silence on a repeat.
	if (first) {
		U_LOG_W("weave(#1699): bound present-owner window id 0x%" PRIx64, window_id);
	} else if (changed) {
		U_LOG_I("weave(#1699): present-owner window id now 0x%" PRIx64, window_id);
	}
	return true;
}

bool
comp_multi_weave_set_window_geometry(struct xrt_compositor *xc,
                                     int32_t origin_x,
                                     int32_t origin_y,
                                     uint32_t client_w,
                                     uint32_t client_h,
                                     int32_t display_id)
{
	return comp_multi_weave_set_window_geometry_logical(xc, origin_x, origin_y, client_w, client_h, display_id,
	                                                    NULL);
}

bool
comp_multi_weave_set_window_geometry_logical(struct xrt_compositor *xc,
                                             int32_t origin_x,
                                             int32_t origin_y,
                                             uint32_t client_w,
                                             uint32_t client_h,
                                             int32_t display_id,
                                             const struct xrt_weave_logical_origin *logical)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || client_w == 0 || client_h == 0 ||
	    weave_unnamed_call_refused(mc, "a window geometry")) {
		return false;
	}
	// v12 (browser-pvt#180): verbatim, or cleared — never derived.
	struct xrt_weave_logical_origin lo = {0};
	if (logical != NULL && logical->valid) {
		lo = *logical;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	const bool changed = !MW(mc)->have_geometry || MW(mc)->win_x != origin_x || MW(mc)->win_y != origin_y ||
	                     MW(mc)->win_w != client_w || MW(mc)->win_h != client_h ||
	                     MW(mc)->win_display_id != display_id;
	const bool logical_first = lo.valid && !MW(mc)->win_logical.valid;
	const bool geometry_lifecycle = !MW(mc)->have_geometry || MW(mc)->win_display_id != display_id;
	MW(mc)->have_geometry = true;
	MW(mc)->win_x = origin_x;
	MW(mc)->win_y = origin_y;
	MW(mc)->win_w = client_w;
	MW(mc)->win_h = client_h;
	MW(mc)->win_display_id = display_id;
	MW(mc)->win_logical = lo;
	MW(mc)->geometry_dirty = MW(mc)->geometry_dirty || changed;
	if (changed) {
		MW(mc)->win_geometry_generation++; // v27: what a window object's state reports
	}
	os_mutex_unlock(&MW(mc)->mutex);
	if (changed) {
		// The caller re-publishes every frame and a drag / resize changes the
		// rect on every one: WARN for the first geometry and a display change,
		// INFO for a move or resize.
		U_LOG_IFL((geometry_lifecycle ? U_LOGGING_WARN : U_LOGGING_INFO), u_log_get_global_level(),
		          "weave(#1699): present-owner window %d,%d %ux%u on display %d", origin_x, origin_y, client_w,
		          client_h, display_id);
	}
	if (logical_first) {
		// One-off per transition (not per move): the caller now reports its
		// logical origin, so outputs carry a move-sync-taggable origin.
		U_LOG_W(
		    "weave(v12): present-owner publishes its logical origin (%d,%d) @ scale %.4f — woven outputs "
		    "report it for move-sync tagging",
		    lo.x, lo.y, (double)lo.scale);
	}
	return true;
}

bool
comp_multi_weave_submit(struct xrt_compositor *xc,
                        xrt_graphics_buffer_handle_t in_handle,
                        int32_t rect_x,
                        int32_t rect_y,
                        uint32_t rect_w,
                        uint32_t rect_h,
                        uint32_t rect_count,
                        const struct xrt_rect *rects,
                        xrt_graphics_buffer_handle_t overlay_handle,
                        bool weave_frame_first,
                        const struct xrt_weave_atlas_layout *layout,
                        uint32_t flat_rect_count,
                        const struct xrt_rect *flat_rects,
                        uint32_t *out_width,
                        uint32_t *out_height,
                        uint64_t *out_fence_value,
                        struct xrt_eye_positions *out_eyes)
{
	// v8 (browser#88): the flat regions are painted flat in the output
	// (weave_flat_rects — no desktop-Linux DP has a per-region lens to wish).

	// Every received fd is ours from here and is closed exactly once, at the
	// bottom — hit, miss, refusal or error (file header, rule 1).
	int in_fd = in_handle;
	int ov_fd = overlay_handle;

	struct multi_compositor *mc = multi_compositor(xc);
	struct vk_bundle *vk = weave_get_vk(mc);
	if (mc == NULL || mc->msc == NULL || vk == NULL || in_fd < 0 || weave_unnamed_call_refused(mc, "a submit")) {
		weave_close_fd(&in_fd);
		weave_close_fd(&ov_fd);
		return false;
	}

	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);

	// XR_DXR_lift §6: this submit's lifted rects, taken NOW so every exit path
	// consumes them (a set is valid for exactly one submit).
	struct weave_lift_set lift;
	lift.count = comp_multi_weave_lift_take(&MW(mc)->lift, &lift.owner, lift.rects);

	bool ok = false;
	do {
		if (!weave_window_pre_submit(vk, mc)) {
			break; // v27: the window cannot be woven now; its state says why
		}
		if (!weave_ensure_engine(vk, mc) || !weave_wait_prev_frame(vk, mc, false)) {
			break;
		}

		uint32_t in_w = 0, in_h = 0;
		weave_stage_a_input_dims(mc, rect_x, rect_y, rect_w, rect_h, rect_count, rects, layout, &in_w, &in_h);
		struct comp_multi_weave_linux_slot *in =
		    weave_cache_acquire(vk, mc, MW(mc)->in_slots, in_fd, NULL, in_w, in_h, "input");
		if (in == NULL) {
			break;
		}

		// v4 overlay: window-sized premul atlas, same import cache shape. A
		// chained overlay that cannot be imported REFUSES the submit, before
		// the woven output is touched (the D3D11 service's rule, see
		// weave_overlay_refused): the caller then still holds the last
		// composed frame and decides itself whether to hold it or to paint its
		// 2D on its own. Dropping the overlay and weaving anyway would hand
		// back a "successful" frame with the caller's 2D missing.
		//
		// Resize race: an overlay known not to be window-sized is ignored
		// for this frame, not imported at the window's size and not refused
		// (weave_overlay_gate; weave_stage_a_overlay_stale says how its real
		// size is known without a size on the wire).
		struct comp_multi_weave_linux_slot *ov = NULL;
		bool use_ov = ov_fd >= 0;
		uint32_t exp_w = 0, exp_h = 0;
		if (use_ov && weave_overlay_expected_dims(mc, layout, rect_count, in_w, in_h, rect_x, rect_y, rect_w,
		                                          rect_h, &exp_w, &exp_h)) {
			uint32_t real_w = 0, real_h = 0;
			uint64_t real_bytes = 0;
			const bool stale = weave_stage_a_overlay_stale(MW(mc)->ov_slots, ov_fd, exp_w, exp_h, &real_w,
			                                               &real_h, &real_bytes);
			use_ov = weave_overlay_gate(mc, stale, real_w, real_h, real_bytes, exp_w, exp_h);
		}
		if (use_ov) {
			uint32_t ov_w = MW(mc)->have_geometry ? MW(mc)->win_w : in_w;
			uint32_t ov_h = MW(mc)->have_geometry ? MW(mc)->win_h : in_h;
			ov = weave_cache_acquire(vk, mc, MW(mc)->ov_slots, ov_fd, NULL, ov_w, ov_h, "overlay");
			if (ov == NULL) {
				weave_overlay_refused(mc);
				break;
			}
		}

		const bool want_dmabuf_out = weave_want_dmabuf_output(vk, mc, false);
		int unused_release_fd = -1;
		if (!weave_run_frame(vk, mc, in, ov, rect_x, rect_y, rect_w, rect_h, rect_count, rects,
		                     weave_frame_first, layout, flat_rect_count, flat_rects, &lift, want_dmabuf_out,
		                     false /* no acquire sem */, false /* synchronous */, &unused_release_fd, out_width,
		                     out_height, out_fence_value, out_eyes, NULL /* v12: dma-buf path only */)) {
			break;
		}
		ok = true;
		weave_window_post_submit(vk, mc, rect_x, rect_y, rect_w, rect_h, rect_count, rects, flat_rect_count,
		                         flat_rects);
	} while (false);

	os_mutex_unlock(&MW(mc)->mutex);

	// Rule 1: the received fds, whatever happened above. An import that needed
	// one was handed its own dup.
	weave_close_fd(&in_fd);
	weave_close_fd(&ov_fd);
	return ok;
}

bool
comp_multi_weave_export_output(struct xrt_compositor *xc,
                               xrt_graphics_buffer_handle_t *out_handle,
                               uint32_t *out_width,
                               uint32_t *out_height)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || !MW(mc)->mutex_initialized) {
		return false;
	}
	os_mutex_lock(&MW(mc)->mutex);
	bool ok = false;
	if (MW(mc)->out_is_dmabuf) {
		// This caller wants the stage-A OPAQUE_FD kind; the current allocation
		// is a dma-buf, which cannot be exported as OPAQUE_FD. Nothing this
		// frame ("nothing yet", #1427 — the client retries); the next submit
		// reallocates the kind asked for.
		MW(mc)->out_kind_req = 1;
		if (!MW(mc)->out_kind_warned) {
			MW(mc)->out_kind_warned = true;
			U_LOG_W("weave(#1699): client asked for an OPAQUE_FD output over a dma-buf one — reallocating");
		}
	} else if (MW(mc)->out_fd >= 0 && MW(mc)->out_w != 0) {
		// Hand out the CACHED fd without a dup: the plain weave_get_output
		// handler sends it (generated out_handles → ipc_send_fds, SCM_RIGHTS
		// installs the peer's own copy) and never closes it — unchanged by the
		// v10 wire (#1712), whose defer-close parking covers only the dma-buf
		// calls. A dup here would leak one fd per (re)allocation. Ownership
		// stays with the engine, which closes it on reallocation / teardown.
		// (comp_multi_weave_export_output_dmabuf is the opposite contract: its
		// handler parks and closes what it is given, so stage B hands out one
		// dup per call.)
		*out_handle = MW(mc)->out_fd;
		*out_width = MW(mc)->out_w;
		*out_height = MW(mc)->out_h;
		ok = true;
	}
	os_mutex_unlock(&MW(mc)->mutex);
	return ok;
}

bool
comp_multi_weave_export_fence(struct xrt_compositor *xc, xrt_graphics_sync_handle_t *out_handle)
{
	// Stage A is synchronous: xrWeaveSubmitDXR returning is the completion
	// signal, so there is no fence to export. Stage B's per-frame release
	// sync_file rides the submit reply (comp_multi_weave_submit_dmabuf), not
	// this latched once-per-allocation call.
	(void)xc;
	(void)out_handle;
	return false;
}

bool
comp_multi_weave_submit_dmabuf(struct xrt_compositor *xc,
                               const struct xrt_weave_dmabuf_desc *in,
                               const struct xrt_weave_dmabuf_desc *overlay,
                               int acquire_fence_fd,
                               int32_t rect_x,
                               int32_t rect_y,
                               uint32_t rect_w,
                               uint32_t rect_h,
                               uint32_t rect_count,
                               const struct xrt_rect *rects,
                               bool weave_frame_first,
                               const struct xrt_weave_atlas_layout *layout,
                               uint32_t flat_rect_count,
                               const struct xrt_rect *flat_rects,
                               int *out_release_fence_fd,
                               uint32_t *out_width,
                               uint32_t *out_height,
                               uint64_t *out_fence_value,
                               struct xrt_eye_positions *out_eyes,
                               struct xrt_weave_woven_origin *out_origin)
{
	if (out_release_fence_fd != NULL) {
		*out_release_fence_fd = -1;
	}
	if (out_origin != NULL) {
		memset(out_origin, 0, sizeof(*out_origin));
	}

	// Every fd handed in is the engine's from here (xrt_weave_dmabuf.h): the
	// received input / overlay fds are closed exactly once at the bottom (the
	// imports are handed dups), and the acquire fence is consumed by
	// weave_take_acquire_fence or closed on a refusal before it.
	int in_fd = in != NULL ? in->fd : -1;
	int ov_fd = overlay != NULL ? overlay->fd : -1;
	int acq_fd = acquire_fence_fd;

	struct multi_compositor *mc = multi_compositor(xc);
	struct vk_bundle *vk = weave_get_vk(mc);
	if (mc == NULL || mc->msc == NULL || vk == NULL || in_fd < 0 || out_release_fence_fd == NULL ||
	    weave_unnamed_call_refused(mc, "a submit")) {
		weave_close_fd(&in_fd);
		weave_close_fd(&ov_fd);
		weave_close_fd(&acq_fd);
		return false;
	}

	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	weave_stage_begin();

	// XR_DXR_lift §6: this submit's lifted rects (valid for exactly one submit).
	struct weave_lift_set lift;
	lift.count = comp_multi_weave_lift_take(&MW(mc)->lift, &lift.owner, lift.rects);

	bool ok = false;
	do {
		if (!weave_window_pre_submit(vk, mc)) {
			break; // v27: the window cannot be woven now; its state says why
		}
		if (!weave_ensure_engine(vk, mc)) {
			break;
		}
		if (!vk_dmabuf_supported(vk)) {
			if (!MW(mc)->dmabuf_unsupported_warned) {
				MW(mc)->dmabuf_unsupported_warned = true;
				U_LOG_W(
				    "weave(#1699): dma-buf submit REFUSED — the service's Vulkan device lacks "
				    "VK_EXT_external_memory_dma_buf / _image_drm_format_modifier / "
				    "_queue_family_foreign");
			}
			break;
		}
		// Frame N-1 must be complete before its command buffers, scratch and
		// cache slots are reused (the stage-B completion model).
		if (!weave_wait_prev_frame(vk, mc, false)) {
			break;
		}
		weave_stage_mark(WST_PREV);

		struct comp_multi_weave_linux_slot *in_slot =
		    weave_cache_acquire(vk, mc, MW(mc)->in_slots, in_fd, in, in->width, in->height, "input");
		if (in_slot == NULL) {
			break;
		}
		// Resize race: an overlay whose declared size is not the window's is
		// ignored for this frame — not imported, not refused
		// (weave_overlay_gate). Its fd still closes in the epilogue.
		struct comp_multi_weave_linux_slot *ov_slot = NULL;
		bool use_ov = ov_fd >= 0;
		uint32_t exp_w = 0, exp_h = 0;
		if (use_ov && weave_overlay_expected_dims(mc, layout, rect_count, in->width, in->height, rect_x, rect_y,
		                                          rect_w, rect_h, &exp_w, &exp_h)) {
			const bool stale = overlay->width != exp_w || overlay->height != exp_h;
			use_ov = weave_overlay_gate(mc, stale, overlay->width, overlay->height, 0, exp_w, exp_h);
		}
		if (use_ov) {
			ov_slot = weave_cache_acquire(vk, mc, MW(mc)->ov_slots, ov_fd, overlay, overlay->width,
			                              overlay->height, "overlay");
			if (ov_slot == NULL) {
				// Refused before the acquire fence is taken and before the
				// woven output is touched (weave_overlay_refused). The fence
				// closes in the epilogue below.
				weave_overlay_refused(mc);
				break;
			}
		}

		weave_stage_mark(WST_IMPORT);

		// Last step before recording: the acquire fence (consumed here on
		// every path, so no refusal below may leave it open).
		bool wait_acquire = false;
		int fence = acq_fd;
		acq_fd = -1;
		if (!weave_take_acquire_fence(vk, mc, fence, &wait_acquire)) {
			break;
		}
		weave_stage_mark(WST_ACQUIRE);

		const bool want_dmabuf_out = weave_want_dmabuf_output(vk, mc, true);
		int release_fd = -1;
		if (!weave_run_frame(vk, mc, in_slot, ov_slot, rect_x, rect_y, rect_w, rect_h, rect_count, rects,
		                     weave_frame_first, layout, flat_rect_count, flat_rects, &lift, want_dmabuf_out,
		                     wait_acquire, true /* release sync_file */, &release_fd, out_width, out_height,
		                     out_fence_value, out_eyes, out_origin)) {
			if (wait_acquire) {
				// The temporary payload may be unconsumed (nothing was
				// submitted): replace acquire_sem so the next import starts
				// from a clean binary semaphore.
				weave_reset_acquire_sem(vk, mc);
			}
			break;
		}
		*out_release_fence_fd = release_fd; // the handler owns it: sends + closes it after the reply
		ok = true;
		weave_window_post_submit(vk, mc, rect_x, rect_y, rect_w, rect_h, rect_count, rects, flat_rect_count,
		                         flat_rects);
	} while (false);

	weave_stage_end(mc, ok);
	os_mutex_unlock(&MW(mc)->mutex);

	weave_close_fd(&in_fd);
	weave_close_fd(&ov_fd);
	weave_close_fd(&acq_fd);
	return ok;
}

bool
comp_multi_weave_export_output_dmabuf(struct xrt_compositor *xc, struct xrt_weave_dmabuf_output_desc *out)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (out == NULL) {
		return false;
	}
	out->fd = -1;
	if (mc == NULL || !MW(mc)->mutex_initialized) {
		return false;
	}
	os_mutex_lock(&MW(mc)->mutex);
	bool ok = false;
	if (MW(mc)->out_image != VK_NULL_HANDLE && !MW(mc)->out_is_dmabuf) {
		// This caller wants a dma-buf; the current allocation is stage A's
		// OPAQUE_FD. "Nothing yet" this frame; the next submit reallocates.
		MW(mc)->out_kind_req = 2;
		if (!MW(mc)->out_kind_warned) {
			MW(mc)->out_kind_warned = true;
			U_LOG_W("weave(#1699): client asked for a dma-buf output over an OPAQUE_FD one — reallocating");
		}
	} else if (MW(mc)->out_is_dmabuf && MW(mc)->out_fd >= 0) {
		// A FRESH dup per call: the dma-buf handler parks what it is handed
		// and closes it after the reply (#1712), while the engine keeps its
		// own fd for the allocation's lifetime.
		int fd = fcntl(MW(mc)->out_fd, F_DUPFD_CLOEXEC, 0);
		if (fd >= 0) {
			*out = MW(mc)->out_dmabuf;
			out->fd = fd;
			ok = true;
		} else {
			U_LOG_E("weave(#1699): dup(output dma-buf) failed: %s", strerror(errno));
		}
	}
	os_mutex_unlock(&MW(mc)->mutex);
	return ok;
}

bool
comp_multi_weave_set_screen_flat_regions(struct xrt_compositor *xc,
                                         uint32_t rect_count,
                                         const struct xrt_rect *screen_rects)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || rect_count > WEAVE_SCREEN_FLAT_MAX ||
	    (rect_count > 0 && screen_rects == NULL) || weave_unnamed_call_refused(mc, "a flat-region latch")) {
		return false;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	// SET, not add: the latch is replaced wholesale, and count 0 clears it.
	for (uint32_t i = 0; i < rect_count; i++) {
		MW(mc)->screen_flat_rects[i] = screen_rects[i];
	}
	const bool changed = rect_count != MW(mc)->screen_flat_rect_count;
	MW(mc)->screen_flat_rect_count = rect_count;
	os_mutex_unlock(&MW(mc)->mutex);
	if (changed) {
		// A caller may re-latch the same furniture on every layout pass; log
		// a change of count only.
		U_LOG_W(
		    "weave(#1699): sticky screen flat regions latched: %u rect(s) (painted flat from the next submit)",
		    rect_count);
	}
	return true;
}

bool
comp_multi_weave_snap_window_rect(struct xrt_compositor *xc,
                                  int32_t origin_x,
                                  int32_t origin_y,
                                  int32_t target_x,
                                  int32_t target_y,
                                  int32_t *out_snapped_x,
                                  int32_t *out_snapped_y)
{
	// The real snap, through THIS engine's DP (the service has no other one):
	// its xrt_display_processor_vk snap_window_rect slot, the same slot the
	// in-process vk_native compositor uses (#1588). Before the first submit
	// brought the DP up — or for a DP without the slot — the wrapper writes the
	// target through and returns false: identity, as spec §5c defines it.
	struct multi_compositor *mc = multi_compositor(xc);
	if (out_snapped_x == NULL || out_snapped_y == NULL) {
		return false;
	}
	*out_snapped_x = target_x;
	*out_snapped_y = target_y;
	if (mc == NULL || mc->msc == NULL) {
		return false;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	bool snapped =
	    xrt_display_processor_vk_snap_window_rect((struct xrt_display_processor_vk *)MW(mc)->dp, origin_x, origin_y,
	                                              target_x, target_y, out_snapped_x, out_snapped_y);
	os_mutex_unlock(&MW(mc)->mutex);
	return snapped;
}

bool
comp_multi_weave_linux_request_display_mode(struct multi_compositor *mc, bool enable_3d)
{
	if (mc == NULL || mc->msc == NULL) {
		return false;
	}
	if (weave_session_kind(mc) == U_WEAVE_SESSION_KIND_OBJECTS) {
		// v27: the 3D areas its windows declare are this client's only say over
		// the panel. Accepted and ignored, as the state tracker does.
		if (!mc->weave_windows->mode_request_logged) {
			mc->weave_windows->mode_request_logged = true;
			U_LOG_W(
			    "weave(v27): a hardware %s request from a client that weaves window objects is ignored: "
			    "the 3D areas its windows declare are its only say over the panel. Logged once.",
			    enable_3d ? "3D" : "2D");
		}
		return true;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	// The standing wish: read again at engine bring-up if the DP is not there yet.
	const bool had_pending_2d = MW(mc)->dp == NULL && !mc->hardware_display_3d;
	mc->hardware_display_3d = enable_3d;
	bool ok = true;
	if (MW(mc)->dp != NULL) {
		ok = weave_apply_display_mode_locked(mc, enable_3d, "xrRequestDisplayModeDXR");
	} else if (enable_3d && had_pending_2d) {
		U_LOG_W(
		    "weave(#1699): hardware 3D requested before the weave engine exists — the recorded 2D request is "
		    "withdrawn; 3D is re-asserted at bring-up");
	} else if (enable_3d) {
		U_LOG_W("weave(#1699): hardware 3D requested before the weave engine exists — recorded, re-asserted "
		        "when the engine comes up (the panel may be 2D from an earlier client)");
	} else if (!enable_3d) {
		U_LOG_W(
		    "weave(#1699): hardware 2D requested before the weave engine exists — recorded, applied when "
		    "the engine comes up");
	}
	os_mutex_unlock(&MW(mc)->mutex);
	return ok;
}

void
comp_multi_weave_linux_set_mono_in_2d(struct xrt_compositor *xc, bool mono_in_2d)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		return;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	MW(mc)->mono_in_2d = mono_in_2d;
	os_mutex_unlock(&MW(mc)->mutex);
}

void
comp_multi_weave_linux_set_overlay_hints(struct xrt_compositor *xc, bool overlay_unchanged, float filter_strength)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		return;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	MW(mc)->overlay_unchanged = overlay_unchanged;
	// Out of range (incl. NaN) = not set by the app: the DP's own default.
	MW(mc)->overlay_filter_strength =
	    (filter_strength >= 0.0f && filter_strength <= 1.0f) ? filter_strength : -1.0f;
	os_mutex_unlock(&MW(mc)->mutex);
}

void
comp_multi_weave_linux_set_capture_tag(struct xrt_compositor *xc, const char *tag)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		return;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	if (MW(mc)->win_object) {
		// v27: one trigger and one set of files per WINDOW, named by the handle
		// the app created it with, so several windows (and several clients of
		// one executable) never write the same file:
		// displayxr_atlas_trigger.<exe>.w<handle> -> displayxr_atlas.<exe>.w<handle>{.input,,.woven}.png
		snprintf(MW(mc)->capture.tag, sizeof(MW(mc)->capture.tag), "%s.w%" PRIu64, tag != NULL ? tag : "",
		         MW(mc)->window_id);
	} else {
		snprintf(MW(mc)->capture.tag, sizeof(MW(mc)->capture.tag), "%s", tag != NULL ? tag : "");
	}
	os_mutex_unlock(&MW(mc)->mutex);
}

void
comp_multi_weave_linux_set_head_modes(struct xrt_compositor *xc, const struct xrt_rendering_mode *modes, uint32_t count)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		return;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	const uint32_t n = (modes != NULL && count > 0) ? (count < 2 ? count : 2) : 0;
	for (uint32_t i = 0; i < n; i++) {
		MW(mc)->head_modes[i] = modes[i];
	}
	MW(mc)->head_mode_count = n;
	os_mutex_unlock(&MW(mc)->mutex);
}

//! The bound window as this session's own bind / geometry calls described it
//! (read unlocked, the trade multi_compositor_get_window_metrics makes: a torn
//! read during a drag costs one tick of a stale match).
static void
weave_window_key(const struct multi_weave_linux *w, struct u_weave_window_key *out)
{
	U_ZERO(out);
	out->valid = w->have_geometry && w->win_w > 0 && w->win_h > 0;
	out->window_id = w->window_bound ? w->window_id : 0;
	out->x = w->win_x;
	out->y = w->win_y;
	out->w = w->win_w;
	out->h = w->win_h;
}

bool
comp_multi_weave_get_window_key(struct xrt_compositor *xc, struct u_weave_window_key *out_key)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (out_key == NULL) {
		return false;
	}
	U_ZERO(out_key);
	if (mc == NULL || mc->msc == NULL) {
		return false;
	}
	weave_window_key(MW(mc), out_key);
	return out_key->valid;
}

bool
comp_multi_weave_get_published_table(struct xrt_compositor *xc,
                                     struct u_weave_window_key *out_key,
                                     struct xrt_effective_mode_table *out_table)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (out_key == NULL || out_table == NULL) {
		return false;
	}
	U_ZERO(out_key);
	U_ZERO(out_table);
	if (mc == NULL || mc->msc == NULL) {
		return false;
	}
	struct multi_weave_linux *w = MW(mc);
	weave_window_key(w, out_key);
	if (!w->pub_mutex_initialized) {
		return false;
	}
	os_mutex_lock(&w->pub_mutex);
	const bool weaves = w->pub_weaves;
	*out_table = w->pub_eff;
	os_mutex_unlock(&w->pub_mutex);
	return weaves && out_key->valid;
}

bool
comp_multi_weave_get_published_segments(struct xrt_compositor *xc,
                                        struct u_weave_window_key *out_key,
                                        struct xrt_segment_metrics *out)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (out_key == NULL || out == NULL) {
		return false;
	}
	U_ZERO(out_key);
	U_ZERO(out);
	if (mc == NULL || mc->msc == NULL) {
		return false;
	}
	struct multi_weave_linux *w = MW(mc);
	weave_window_key(w, out_key);
	if (!w->pub_mutex_initialized) {
		return false;
	}
	os_mutex_lock(&w->pub_mutex);
	const bool weaves = w->pub_weaves;
	*out = w->pub_segs;
	os_mutex_unlock(&w->pub_mutex);
	if (!weaves || out->count == 0 || out->count > XRT_MAX_SEGMENTS) {
		U_ZERO(out);
		return false;
	}
	return true;
}

void
comp_multi_weave_set_cursor_request(struct xrt_compositor *xc, const struct xrt_weave_cursor_request *req)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || req == NULL) {
		return;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	comp_multi_weave_cursor_set_request(&MW(mc)->cursor, req);
	os_mutex_unlock(&MW(mc)->mutex);
}

void
comp_multi_weave_get_cursor_state(struct xrt_compositor *xc, struct xrt_weave_cursor_state *out_state)
{
	U_ZERO(out_state);
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || !MW(mc)->mutex_initialized) {
		return;
	}
	os_mutex_lock(&MW(mc)->mutex);
	comp_multi_weave_cursor_get_state(&MW(mc)->cursor, out_state);
	os_mutex_unlock(&MW(mc)->mutex);
}

void
comp_multi_weave_linux_set_cursor_sprite(struct xrt_compositor *xc,
                                         int fd,
                                         const struct xrt_weave_dmabuf_desc *desc,
                                         const struct xrt_weave_cursor_sprite_texture *info)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || info == NULL || fd < 0) {
		weave_close_fd(&fd);
		return;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	// Latest wins: an unconsumed older carrier is dropped. NULL pixels = the
	// engine holds this carrier on its GPU (imported by the next submit whose
	// request names this generation).
	weave_cursor_drop_parked(mc);
	if (comp_multi_weave_cursor_stage_texture(&MW(mc)->cursor, info, NULL)) {
		MW(mc)->cursor_tex_pending = true;
		MW(mc)->cursor_tex_fd = fd;
		MW(mc)->cursor_tex_is_dmabuf = desc != NULL;
		if (desc != NULL) {
			MW(mc)->cursor_tex_desc = *desc;
		}
		MW(mc)->cursor_tex_w = info->width;
		MW(mc)->cursor_tex_h = info->height;
		fd = -1;
	}
	os_mutex_unlock(&MW(mc)->mutex);
	weave_close_fd(&fd);
}

void
comp_multi_weave_linux_present_feedback(struct xrt_compositor *xc, const struct xrt_weave_present_feedback *feedback)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || feedback == NULL || feedback->entry_count == 0) {
		return;
	}
	if (!weave_pf_enabled()) {
		return;
	}
	const uint32_t count = feedback->entry_count < XRT_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES
	                           ? feedback->entry_count
	                           : XRT_WEAVE_PRESENT_FEEDBACK_MAX_ENTRIES;
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	const uint64_t now_ns = os_monotonic_get_ns();
	MW(mc)->pf_seen = true;
	for (uint32_t i = 0; i < count; i++) {
		const enum comp_weave_pf_verdict v = comp_weave_pf_report(
		    &MW(mc)->pf, feedback->entries[i].fence_value, feedback->entries[i].actual_present_time_ns, now_ns);
		if (v == COMP_WEAVE_PF_ACCEPTED && !MW(mc)->pf_logged_first) {
			MW(mc)->pf_logged_first = true;
			U_LOG_W("#206: weave present feedback (v21) - first report accepted (fence %" PRIu64
			        "): weave->scanout residual %.2f ms; the DP's predicted scanout now follows the "
			        "caller's present times (DXR_WEAVE_PRESENT_FEEDBACK=0 ignores them)",
			        feedback->entries[i].fence_value, comp_weave_pf_predict(&MW(mc)->pf, now_ns) / 1e6);
		}
	}
	os_mutex_unlock(&MW(mc)->mutex);
}

bool
comp_multi_weave_linux_get_display_time(struct xrt_compositor *xc, struct xrt_weave_display_time *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		return false;
	}
	weave_ensure_mutex(mc);
	os_mutex_lock(&MW(mc)->mutex);
	// A prediction for an older fence than the one just returned is stale.
	const bool ok = MW(mc)->pf_display_fence != 0 && MW(mc)->pf_display_fence == MW(mc)->fence_value &&
	                MW(mc)->pf_display.valid != 0;
	if (ok) {
		*out = MW(mc)->pf_display;
	}
	os_mutex_unlock(&MW(mc)->mutex);
	return ok;
}

/*!
 * Tear down the client's CURRENT window state (MW(mc)): the implicit window's
 * or one window object's. @p keep_pub leaves the published copies' lock alive:
 * a window object's slot is reused, and a peer session may be reading it.
 */
static void
weave_fini_current(struct multi_compositor *mc, bool keep_pub)
{
	if (!MW(mc)->mutex_initialized) {
		return;
	}
	struct vk_bundle *vk = weave_get_vk(mc);
	os_mutex_lock(&MW(mc)->mutex);
	// A lift completion deferred to lift_oth finishes first, then the thread
	// ends: nothing below may run under it.
	weave_lift_thread_fini(mc);
	if (vk != NULL) {
		if (MW(mc)->engine_initialized) {
			// Stage B leaves the last frame in flight (and a timed-out stage-A
			// wait can too) — idle before tearing anything down.
			weave_queue_wait_idle(vk);
			MW(mc)->fence_pending = false;
		}
		// XR_DXR_lift §6: the lifted rects' state (pins, pending snapshots) -- idle above.
		weave_mask_fini(vk, MW(mc)); // v27: a window object's mask image (idle above)
		comp_multi_weave_lift_fini(&MW(mc)->lift);
		comp_multi_weave_capture_release(&MW(mc)->capture, vk); // #2207 (idle above)
		// XR_DXR_cursor_depth v10: the cursor pass + the imported carrier (idle above).
		comp_multi_weave_cursor_vk_fini(&MW(mc)->cursor_vk, vk);
		weave_slot_release(vk, &MW(mc)->cursor_slot);
		weave_slots_release_all(vk, MW(mc)->in_slots);
		weave_slots_release_all(vk, MW(mc)->ov_slots);
		weave_release_scratch(vk, mc);
		weave_release_crop(vk, mc);
		weave_release_output(vk, mc);
		if (MW(mc)->overlay_blend_initialized) {
			vk_local2d_composite_fini(&MW(mc)->overlay_blend, vk);
			MW(mc)->overlay_blend_initialized = false;
		}
#ifdef COMP_MULTI_WEAVE_HAVE_SEGMENTS
		// #2218 item 6: the per-screen DPs + crops (the queue is idle above).
		weave_segs_free(vk, mc);
#endif
		weave_window_dp_release(MW(mc));
		if (MW(mc)->render_pass != VK_NULL_HANDLE) {
			vk->vkDestroyRenderPass(vk->device, MW(mc)->render_pass, NULL);
			MW(mc)->render_pass = VK_NULL_HANDLE;
		}
		weave_destroy_sync_semaphores(vk, mc);
		if (MW(mc)->fence != VK_NULL_HANDLE) {
			vk->vkDestroyFence(vk->device, MW(mc)->fence, NULL);
			MW(mc)->fence = VK_NULL_HANDLE;
		}
		if (MW(mc)->cmd_pool != VK_NULL_HANDLE) {
			vk->vkDestroyCommandPool(vk->device, MW(mc)->cmd_pool, NULL);
			MW(mc)->cmd_pool = VK_NULL_HANDLE;
		}
	}
	// fds are process state, not Vulkan state: close them even without a vk.
	weave_close_fd(&MW(mc)->out_fd);
	weave_cursor_drop_parked(mc);
	comp_multi_weave_cursor_fini(&MW(mc)->cursor);
	MW(mc)->engine_initialized = false;
	os_mutex_unlock(&MW(mc)->mutex);
	os_mutex_destroy(&MW(mc)->mutex);
	MW(mc)->mutex_initialized = false;
	if (MW(mc)->pub_mutex_initialized && !keep_pub) {
		os_mutex_destroy(&MW(mc)->pub_mutex);
		MW(mc)->pub_mutex_initialized = false;
	}
}


/*
 *
 * Window objects: the entry points (contract in comp_multi_private.h).
 *
 */

/*
 *
 * Bring-up on a thread of its own (window objects).
 *
 * A window's engine bring-up is mostly the plug-in creating a display
 * processor (0.1 to 0.2 s measured with a vendor weaver). On the submit path
 * that time is taken from the client's connection, which all its windows
 * share: opening a second window would hold the first one's frames. So a
 * window object's engine is brought up by a thread started at its first submit
 * that could be woven (weave_window_pre_submit; never at its create, so a
 * window that is only located for gets no display processor), into a scratch
 * state, and handed over under the window's lock; until then a submit is
 * answered FLAT_NOT_READY at once. That frees the connection, not
 * the GPU: a vendor's creation may wait for the queue to be idle, and a weave
 * of another window that needs the queue then waits with it. The display
 * processor is thus
 * created on one thread and used on others, which the display processor
 * contract allows (xrt_display_processor.h, "Threads").
 * DXR_WEAVE_WINDOW_ASYNC_DP=0 (service environment) brings it up inside that
 * first submit instead, as the implicit window's always is.
 *
 */

DEBUG_GET_ONCE_BOOL_OPTION(dxr_weave_window_async_dp, "DXR_WEAVE_WINDOW_ASYNC_DP", true)

static void *
weave_window_bringup_thread(void *ptr)
{
	struct multi_weave_linux *w = (struct multi_weave_linux *)ptr;
	struct multi_compositor *mc = w->bringup_mc;
	struct vk_bundle *vk = weave_get_vk(mc);
	(void)pthread_setname_np(pthread_self(), "weave_win_up");
	const int64_t t0_ns = os_monotonic_get_ns();
	// win_id / window_id are set before the thread starts and never change.
	struct multi_weave_linux *tmp = U_TYPED_CALLOC(struct multi_weave_linux);
	bool ok = false;
	// DXR_TEST_WEAVE_WINDOW_BRINGUP_MS=N (test hook, off by default): hold the
	// bring-up N ms, so FLAT_NOT_READY and a teardown during a bring-up are
	// reachable with a display processor that is created in a millisecond.
	{
		const char *e = getenv("DXR_TEST_WEAVE_WINDOW_BRINGUP_MS");
		const long hold_ms = e != NULL ? strtol(e, NULL, 10) : 0;
		if (hold_ms > 0 && hold_ms <= 10000) {
			os_nanosleep((int64_t)hold_ms * 1000 * 1000);
		}
	}
	if (tmp != NULL && vk != NULL) {
		tmp->win_object = true;
		tmp->win_id = w->win_id;
		tmp->window_id = w->window_id;
		ok = weave_engine_bringup(vk, mc, tmp);
	}
	const double ms = (double)(os_monotonic_get_ns() - t0_ns) / 1e6;
	os_mutex_lock(&w->mutex);
	if (tmp != NULL) {
		// Whatever was created, also by a bring-up that failed half way: the
		// window's teardown releases it.
		w->cmd_pool = tmp->cmd_pool;
		w->cmd = tmp->cmd;
		w->cmd_post = tmp->cmd_post;
		w->fence = tmp->fence;
		w->render_pass = tmp->render_pass;
		w->dp = tmp->dp;
		w->acquire_sem = tmp->acquire_sem;
		w->release_sem = tmp->release_sem;
	}
	w->engine_initialized = ok;
	w->engine_failed = !ok;
	w->bringup_busy = false;
	os_mutex_unlock(&w->mutex);
	U_LOG_W("weave(v27) window %u: engine bring-up off the submit path took %.0f ms (%s)",
	        tmp != NULL ? tmp->win_id : 0, ms, ok ? "ready" : "FAILED: its submits are refused");
	free(tmp);
	return NULL;
}

//! Start it (the window's lock is held: its first submit that could be woven).
static void
weave_window_bringup_start(struct multi_compositor *mc, struct multi_weave_linux *w)
{
	if (!debug_get_bool_option_dxr_weave_window_async_dp() || weave_get_vk(mc) == NULL) {
		return; // at its first submit, on the submit path
	}
	w->bringup_mc = mc;
	w->bringup_busy = true;
	if (pthread_create(&w->bringup_thread, NULL, weave_window_bringup_thread, w) != 0) {
		w->bringup_busy = false;
		U_LOG_W("weave(v27) window %u: no bring-up thread; its engine comes up inside this submit", w->win_id);
		return;
	}
	w->bringup_started = true;
}

static struct multi_weave_linux_windows *
weave_windows_ensure(struct multi_compositor *mc)
{
	if (mc->weave_windows == NULL) {
		mc->weave_windows = U_TYPED_CALLOC(struct multi_weave_linux_windows);
	}
	return mc->weave_windows;
}

void
comp_multi_weave_linux_set_window_pids(struct xrt_compositor *xc, const int32_t *pids, uint32_t count)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || pids == NULL) {
		return;
	}
	struct multi_weave_linux_windows *ww = weave_windows_ensure(mc);
	if (ww == NULL) {
		return;
	}
	ww->pid_count = 0;
	for (uint32_t i = 0; i < count && ww->pid_count < ARRAY_SIZE(ww->pids); i++) {
		if (pids[i] > 0) {
			ww->pids[ww->pid_count++] = pids[i];
		}
	}
}

/*!
 * Take a window object down: out of the mask first (so no other thread reaches
 * it any more), then its whole engine state. The slot is zeroed for the next
 * create, but for the published copies' lock (see weave_fini_current).
 */
static void
weave_window_teardown(struct multi_compositor *mc, struct multi_weave_linux_window *win)
{
	struct multi_weave_linux *w = &win->st;
	if (w->bringup_started) {
		// Its bring-up hands over (or gives up) first: at most one display
		// processor creation. Never under the window's lock.
		pthread_join(w->bringup_thread, NULL);
		w->bringup_started = false;
	}
	struct multi_weave_linux *prev = mc->weave_cur;
	mc->weave_cur = w;
	weave_ensure_mutex(mc);
	os_mutex_lock(&w->mutex);
	weave_mask_report(weave_get_vk(mc), mc, w, NULL, true);
	os_mutex_unlock(&w->mutex);
	weave_fini_current(mc, true);
	mc->weave_cur = prev == w ? NULL : prev;

	os_mutex_lock(&w->pub_mutex);
	const size_t keep_from = offsetof(struct multi_weave_linux, pub_mutex);
	const size_t keep_to = keep_from + sizeof(w->pub_mutex);
	memset((char *)w, 0, keep_from);
	memset((char *)w + keep_to, 0, sizeof(*w) - keep_to);
	w->pub_mutex_initialized = true;
	win->live = false; // under pub_mutex: a reader on another thread re-checks it there
	os_mutex_unlock(&w->pub_mutex);
	u_wl_window_list_source_release();
}

xrt_result_t
comp_multi_weave_window_create(struct xrt_compositor *xc,
                               uint64_t hwnd,
                               const struct xrt_weave_window_geometry *geometry,
                               uint32_t *out_window_id)
{
	*out_window_id = 0;
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || geometry == NULL) {
		return XRT_ERROR_WEAVE_REFUSED;
	}
	if (!u_weave_session_kind_allows(weave_session_kind(mc), U_WEAVE_SESSION_KIND_OBJECTS)) {
		U_LOG_W(
		    "weave(v27): window object REFUSED: this client already weaves its implicit window (it bound a "
		    "window, gave a geometry or submitted without naming one), and a client weaves its one implicit "
		    "window or window objects, never both");
		return XRT_ERROR_WEAVE_REFUSED;
	}
	struct multi_weave_linux_windows *ww = weave_windows_ensure(mc);
	if (ww == NULL) {
		return XRT_ERROR_WEAVE_REFUSED;
	}
	struct multi_weave_linux_window *win = NULL;
	for (uint32_t i = 0; i < XRT_WEAVE_MAX_WINDOWS && win == NULL; i++) {
		if (!ww->win[i].live) {
			win = &ww->win[i];
		}
	}
	if (win == NULL) {
		return XRT_ERROR_WEAVE_WINDOW_LIMIT;
	}
	struct multi_weave_linux *w = &win->st;
	win->live = true;
	w->win_object = true;
	w->win_id = ++ww->next_id; // never reused in the client's life
	// The handle is the window's identity: its XID on X11; on Wayland, where a
	// client cannot name its window to another process, the token it put on it.
	w->window_id = hwnd;
	w->window_bound = true;
	pthread_mutex_lock(&g_wmask.lock);
	w->win_order = ++g_wmask.next_order;
	pthread_mutex_unlock(&g_wmask.lock);
	// The desktop shell's window list says what can be seen of it (Wayland).
	u_wl_window_list_source_acquire();

	if (geometry->valid != 0 && geometry->client_w != 0 && geometry->client_h != 0) {
		struct xrt_weave_logical_origin lo = {0};
		if (geometry->logical_valid != 0) {
			lo.valid = true;
			lo.x = geometry->logical_x;
			lo.y = geometry->logical_y;
			lo.scale = geometry->logical_scale;
		}
		struct multi_weave_linux *prev = mc->weave_cur;
		mc->weave_cur = w;
		(void)comp_multi_weave_set_window_geometry_logical(xc, geometry->origin_x, geometry->origin_y,
		                                                   geometry->client_w, geometry->client_h,
		                                                   geometry->display_id, &lo);
		mc->weave_cur = prev;
	}
	{
		// Its locks, nothing else: the engine and its display processor come
		// with its first submit that could be woven (weave_window_pre_submit).
		struct multi_weave_linux *prev = mc->weave_cur;
		mc->weave_cur = w;
		weave_ensure_mutex(mc);
		mc->weave_cur = prev;
	}
	U_LOG_W("weave(v27): window object %u created for handle 0x%" PRIx64
	        " (its own output, fences and geometry, and a display processor of its own from its first "
	        "submit; %u of %u)",
	        w->win_id, hwnd, (uint32_t)(win - ww->win) + 1, (uint32_t)XRT_WEAVE_MAX_WINDOWS);
	*out_window_id = w->win_id;
	return XRT_SUCCESS;
}

xrt_result_t
comp_multi_weave_window_destroy(struct xrt_compositor *xc, uint32_t window_id)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		return XRT_ERROR_WEAVE_REFUSED;
	}
	struct multi_weave_linux_window *win = weave_window_find(mc, window_id);
	if (win == NULL) {
		return XRT_ERROR_WEAVE_REFUSED;
	}
	weave_window_teardown(mc, win);
	U_LOG_W("weave(v27): window object %u destroyed (its areas are out of the screen's mask)", window_id);
	return XRT_SUCCESS;
}

bool
comp_multi_weave_window_select(struct xrt_compositor *xc, uint32_t window_id)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		return false;
	}
	struct multi_weave_linux_window *win = weave_window_find(mc, window_id);
	if (win == NULL) {
		return false;
	}
	mc->weave_cur = &win->st;
	return true;
}

bool
comp_multi_weave_window_submit_empty(struct xrt_compositor *xc, uint32_t window_id)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL) {
		return false;
	}
	struct multi_weave_linux_window *win = weave_window_find(mc, window_id);
	if (win == NULL) {
		return false;
	}
	struct multi_weave_linux *w = &win->st;
	struct multi_weave_linux *prev = mc->weave_cur;
	mc->weave_cur = w;
	weave_ensure_mutex(mc);
	mc->weave_cur = prev;
	os_mutex_lock(&w->mutex);
	// No 3D area: out of the mask now. Its engine stays up for the next submit.
	weave_window_set_state(w, XRT_WEAVE_WINDOW_STATE_FLAT_EMPTY);
	weave_mask_report(weave_get_vk(mc), mc, w, NULL, false);
	os_mutex_unlock(&w->mutex);
	return true;
}

bool
comp_multi_weave_window_get_state(struct xrt_compositor *xc,
                                  uint32_t window_id,
                                  struct xrt_weave_window_state *out_state)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || out_state == NULL) {
		return false;
	}
	struct multi_weave_linux_window *win = weave_window_find(mc, window_id);
	if (win == NULL) {
		return false;
	}
	U_ZERO(out_state);
	out_state->state = win->st.win_state;
	out_state->geometry_generation = win->st.win_geometry_generation;
	return true;
}

/*
 *
 * Per-window reads (ADR-067 section 6.4; contracts in comp_multi_private.h).
 * None of them reads or changes mc->weave_cur.
 *
 */

uint32_t
comp_multi_weave_window_enumerate(struct xrt_compositor *xc, uint32_t *out_ids, uint32_t capacity)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || out_ids == NULL) {
		return 0;
	}
	// Also another client's thread: no lock. The table is allocated once and
	// freed with the compositor; a slot's live / win_id are read as they are
	// (a window created or destroyed right now is seen one call later).
	const struct multi_weave_linux_windows *ww = mc->weave_windows;
	uint32_t n = 0;
	for (uint32_t i = 0; ww != NULL && i < XRT_WEAVE_MAX_WINDOWS && n < capacity; i++) {
		const uint32_t id = ww->win[i].st.win_id;
		if (ww->win[i].live && id != 0) {
			out_ids[n++] = id;
		}
	}
	// Oldest first: ids only grow, slots are reused.
	for (uint32_t a = 1; a < n; a++) {
		const uint32_t v = out_ids[a];
		uint32_t b = a;
		for (; b > 0 && out_ids[b - 1] > v; b--) {
			out_ids[b] = out_ids[b - 1];
		}
		out_ids[b] = v;
	}
	return n;
}

bool
comp_multi_weave_window_get_published(struct xrt_compositor *xc,
                                      uint32_t window_id,
                                      struct u_weave_window_published *out)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || out == NULL) {
		return false;
	}
	U_ZERO(out);
	// Also another client's thread: only the slot's leaf lock (pub_mutex),
	// which outlives the window (the slot is zeroed under it at teardown, so
	// the id is checked again inside).
	struct multi_weave_linux_window *win = weave_window_find(mc, window_id);
	if (win == NULL || !win->st.pub_mutex_initialized) {
		return false;
	}
	struct multi_weave_linux *w = &win->st;
	os_mutex_lock(&w->pub_mutex);
	const bool found = win->live && w->win_id == window_id;
	if (found) {
		// The rect is read as the client's thread writes it (the trade
		// weave_window_key makes): a torn read costs one stale answer.
		weave_window_key(w, &out->key);
		out->weaves = w->pub_weaves;
		out->table = w->pub_eff;
		if (w->pub_weaves && w->pub_segs.count > 0 && w->pub_segs.count <= XRT_MAX_SEGMENTS) {
			out->segments = w->pub_segs;
		}
	}
	os_mutex_unlock(&w->pub_mutex);
	return found;
}

bool
comp_multi_weave_window_get_metrics(struct xrt_compositor *xc, uint32_t window_id, struct xrt_window_metrics *out)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || mc->msc == NULL || out == NULL) {
		return false;
	}
	const struct multi_weave_linux_window *win = weave_window_find(mc, window_id);
	if (win == NULL || !win->st.have_geometry || win->st.win_w == 0 || win->st.win_h == 0) {
		return false;
	}
	// The client's own thread, the one that sets the geometry: no lock.
	const struct multi_weave_linux *w = &win->st;
	const struct xrt_system_compositor_info *info = &mc->msc->base.info;
	struct u_weave_window_metrics_in in = {
	    .win_x = w->win_x,
	    .win_y = w->win_y,
	    .win_w = w->win_w,
	    .win_h = w->win_h,
	    .screen_left = info->display_screen_left,
	    .screen_top = info->display_screen_top,
	    .screen_w = info->display_pixel_width,
	    .screen_h = info->display_pixel_height,
	    .screen_w_m = info->display_width_m,
	    .screen_h_m = info->display_height_m,
	};
	u_weave_window_metrics(&in, out);
	return out->valid;
}

//! The eyes one display processor sees, at @p at_ns (0 = latest). The
//! instance's lock is held by the caller.
static bool
weave_window_dp_eyes(struct xrt_display_processor *dp, int64_t at_ns, struct xrt_eye_positions *out)
{
	struct xrt_display_processor_vk *vdp = (struct xrt_display_processor_vk *)dp;
	bool ok = at_ns > 0 && xrt_display_processor_vk_has_eye_positions_at(vdp) &&
	          xrt_display_processor_vk_get_eye_positions_at(vdp, at_ns, out) && out->valid;
	if (!ok) {
		ok = xrt_display_processor_get_predicted_eye_positions(dp, out) && out->valid;
	}
	if (ok) {
		// The conversion core reads a lifted rect's eyes by its display
		// processor (as every eye query comp_multi answers publishes them).
		comp_multi_conv_eyes_publish((uint64_t)(uintptr_t)dp, out);
	}
	return ok;
}

//! Is @p w one of @p mc's window objects?
static bool
weave_window_is_of(const struct multi_compositor *mc, const struct multi_weave_linux *w)
{
	const struct multi_weave_linux_windows *ww = mc->weave_windows;
	for (uint32_t i = 0; ww != NULL && i < XRT_WEAVE_MAX_WINDOWS; i++) {
		if (w == &ww->win[i].st) {
			return true;
		}
	}
	return false;
}

/*!
 * ADR-067: the eyes of ANOTHER session's woven window object for a locate of
 * window @p own of @p mc, or false when the rule from before applies (a window
 * of @p mc itself is woven, nobody weaves, or the other window could not be
 * read). The decision is comp_weave_eye_cross_pick (comp_multi_weave_eye_pick.h);
 * this reads what it needs and logs one line when the answer changes.
 *
 * The candidates are the windows registered with the screen's mask: every
 * window object that has submitted, of every client. A registered window is
 * alive while g_wmask.lock is held (it leaves that table, under that lock,
 * before its state is torn down), so the lock is held for the whole read and
 * the other window's own lock is only TRIED, as the mask does. Its client is
 * inside a submit when the try fails; the answer is then the viewer that
 * window's last weave was given (at most one frame old).
 *
 * On the asking client's own IPC thread, holding no window lock.
 */
static bool
weave_window_cross_eyes(struct multi_compositor *mc,
                        struct multi_weave_linux *own,
                        int64_t at_timestamp_ns,
                        struct xrt_eye_positions *out)
{
	struct comp_multi_weave_eye_fact facts[U_WSM_MAX_ENTRIES];
	struct multi_weave_linux *who[U_WSM_MAX_ENTRIES];
	uint32_t n = 0;
	bool got = false;
	uint32_t by_id = 0;
	uint64_t by_handle = 0;

	pthread_mutex_lock(&g_wmask.lock);
	for (uint32_t i = 0; i < U_WSM_MAX_ENTRIES && n < COMP_MULTI_WEAVE_EYE_MAX_FACTS; i++) {
		struct multi_weave_linux *o = g_wmask.states[i].w;
		if (g_wmask.states[i].owner == 0 || o == NULL || !o->pub_mutex_initialized) {
			continue;
		}
		os_mutex_lock(&o->pub_mutex);
		const bool woven = o->pub_woven;
		os_mutex_unlock(&o->pub_mutex);
		// The handle and the order are set at the create and never change.
		facts[n].order = g_wmask.states[i].owner;
		facts[n].handle = o->window_id;
		facts[n].own = weave_window_is_of(mc, o);
		facts[n].woven = woven;
		who[n] = o;
		n++;
	}
	const struct comp_multi_weave_eye_answer ans =
	    comp_multi_weave_eye_pick(facts, n, own->window_id, own->eye_by_order);
	if (ans.index >= 0) {
		struct multi_weave_linux *o = who[ans.index];
		by_id = o->win_id;
		by_handle = o->window_id;
		// One call at a time per instance: under its window's lock.
		if (os_mutex_trylock(&o->mutex) == 0) {
			got =
			    o->engine_initialized && o->dp != NULL && weave_window_dp_eyes(o->dp, at_timestamp_ns, out);
			os_mutex_unlock(&o->mutex);
		}
		if (!got) {
			os_mutex_lock(&o->pub_mutex);
			if (o->pub_woven && o->pub_eyes.valid && o->pub_eyes.count > 0) {
				*out = o->pub_eyes;
				got = true;
			}
			os_mutex_unlock(&o->pub_mutex);
		}
	}
	pthread_mutex_unlock(&g_wmask.lock);

	// One line per change of who answers (human-rate: a window starts or stops
	// being woven). Everything but "another session's window" is the rule from
	// before, and is said only when it comes back.
	const bool other = ans.index >= 0;
	const uint8_t from = other ? (uint8_t)ans.from : 0u;
	if (from != own->eye_from || ans.order != own->eye_by_order) {
		own->eye_from = from;
		own->eye_by_order = ans.order;
		if (other) {
			U_LOG_W(
			    "weave(v27) window %u (handle 0x%" PRIx64
			    "): the viewer for its locates is read from another session's window %u (handle 0x%" PRIx64
			    "): %s",
			    own->win_id, own->window_id, by_id, by_handle,
			    ans.from == COMP_WEAVE_EYE_FROM_SAME_WINDOW
			        ? "that session weaves the same window"
			        : "nobody weaves this window, that one is woven on the screen");
		} else {
			U_LOG_W("weave(v27) window %u (handle 0x%" PRIx64
			        "): its locates are answered by its own session again (%s)",
			        own->win_id, own->window_id,
			        ans.from == COMP_WEAVE_EYE_FROM_OWN
			            ? "a window of it is woven"
			            : "no other session's window object is woven: a display processor of its own, else "
			              "the nominal viewer");
		}
	}
	if (!got) {
		out->valid = false;
	}
	return got;
}

bool
comp_multi_weave_window_get_eyes(struct xrt_compositor *xc,
                                 uint32_t window_id,
                                 int64_t at_timestamp_ns,
                                 struct xrt_eye_positions *out)
{
	struct multi_compositor *mc = multi_compositor(xc);
	if (mc == NULL || out == NULL) {
		return false;
	}
	out->valid = false;
	struct multi_weave_linux_window *own = weave_window_find(mc, window_id);
	struct multi_weave_linux_windows *ww = mc->weave_windows;
	if (own == NULL || ww == NULL) {
		return false;
	}
	// The session that locates need not be the one that weaves: when no
	// window of this client is woven, another session's woven window object
	// for the same handle answers, else one on the session screen.
	if (weave_window_cross_eyes(mc, &own->st, at_timestamp_ns, out)) {
		return true;
	}
	// This client's own. Round 0: a window that is woven now, the asked one
	// first (a window that is hidden or flat may have a display processor that
	// follows nobody, while another of the client's is woven for a tracked
	// viewer). Round 1, as before: the window's own display processor, else
	// any other this client has. Every one of a client's is on the session
	// screen (a window wholly on another screen is not woven, and its instance
	// was still made for the session screen). One call at a time per
	// instance: under its window's lock, which only this thread takes for
	// long. An engine that is still coming up has no display processor yet.
	for (uint32_t round = 0; round < 2; round++) {
		for (uint32_t pass = 0; pass < 1 + XRT_WEAVE_MAX_WINDOWS; pass++) {
			struct multi_weave_linux_window *win = pass == 0 ? own : &ww->win[pass - 1];
			if ((pass > 0 && (win == own || !win->live)) || !win->st.mutex_initialized) {
				continue;
			}
			struct multi_weave_linux *w = &win->st;
			os_mutex_lock(&w->mutex);
			const bool ok = (round == 1 || w->win_state == XRT_WEAVE_WINDOW_STATE_WOVEN) &&
			                w->engine_initialized && w->dp != NULL &&
			                weave_window_dp_eyes(w->dp, at_timestamp_ns, out);
			os_mutex_unlock(&w->mutex);
			if (ok) {
				return true;
			}
		}
	}
	out->valid = false;
	return false;
}

void
comp_multi_weave_fini(struct multi_compositor *mc)
{
	if (mc == NULL) {
		return;
	}
	// The window objects the client left behind, then its implicit window.
	// The follow-up read first: it reads through the windows and tells mc.
	struct multi_weave_linux_windows *ww = mc->weave_windows;
	weave_windows_hw_follow_stop(ww);
	for (uint32_t i = 0; ww != NULL && i < XRT_WEAVE_MAX_WINDOWS; i++) {
		if (ww->win[i].live) {
			weave_window_teardown(mc, &ww->win[i]);
		}
		if (ww->win[i].st.pub_mutex_initialized) {
			os_mutex_destroy(&ww->win[i].st.pub_mutex);
			ww->win[i].st.pub_mutex_initialized = false;
		}
	}
	mc->weave_cur = NULL;
	weave_fini_current(mc, false);
	mc->weave_windows = NULL;
	free(ww);
}

#endif // XRT_OS_LINUX_DESKTOP
