// Copyright 2026, DisplayXR
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  XR_DXR_weave desktop-Linux probe (#1699 R2) — headless present-owner
 *         harness for the stage-A (OPAQUE_FD, synchronous) weave contract.
 *
 * The Linux sibling of weave_probe_vk_macos (#759), reduced to the pure
 * service contract — no window, no swapchain, no presentation, CPU-verifiable:
 *
 *   1. Headless Vulkan device (the one the runtime names via
 *      XR_KHR_vulkan_enable) and a forced-IPC OpenXR session. Enabling
 *      XR_DXR_weave makes the client a PRESENT_OWNER.
 *   2. xrWeaveBindWindow2DXR(fake id) with an explicit XrWeaveWindowGeometryDXR
 *      (stage A infers the input extent from it, and the service feeds its
 *      origin to the DP phase slot).
 *   3. Vulkan-renders (buffer upload) a window-sized BGRA input into an
 *      exportable OPAQUE_FD image with two squeezed-SBS rects:
 *        rect A: left eye WHITE, right eye BLACK  -> anaglyph weave = RED
 *        rect B: left eye BLACK, right eye WHITE  -> anaglyph weave = CYAN
 *      (sim_display anaglyph.frag: out = (left.r, right.g, right.b, ...).)
 *      A second, identical input is allocated too; the long run alternates the
 *      two, exercising the service's multi-slot import cache.
 *   4. Batched xrWeaveSubmitDXR (spec v3) + v4 overlay (magenta bar) + v5
 *      firstChunk. The first submit hands back the woven output as an
 *      OPAQUE_FD; the probe imports it on its own device and reads it back.
 *   5. N frames (default 600): the fd counts of this process and (with
 *      --service-pid) of the service must stay flat.
 *   6. Spec-v6 N-view atlas (2x1 red|cyan, zero-copy) -> WHITE.
 *
 * Both the stage-A run and --dmabuf also run the resize race (spec v17): an
 * overlay whose size is not the window's must be ignored for its frames —
 * accepted, woven, nothing of it composited — and the window-sized overlay
 * composited again right after (stale_check).
 *
 * Stage-A image contract (both sides, identical creation parameters — a
 * requirement of a dedicated OPAQUE_FD import): VK_FORMAT_B8G8R8A8_UNORM, 2D,
 * 1 mip, 1 layer, TILING_OPTIMAL, usage COLOR_ATTACHMENT | SAMPLED |
 * TRANSFER_SRC | TRANSFER_DST, dedicated allocation, exported OPAQUE_FD; the
 * producer releases the image to VK_QUEUE_FAMILY_EXTERNAL in GENERAL, and
 * acquires the output from it in GENERAL.
 *
 * --dmabuf (stage B, spec v10): inputs + overlay are exportable dma-bufs with
 * the driver's DRM format modifier (input[1] in DRM ABGR8888 byte order, so
 * both fourcc mappings run), handed over with XrWeaveDmabufDescDXR /
 * XrWeaveOverlayDmabufDescDXR and a LIVE acquire sync_file (the probe's upload
 * is not CPU-waited: the service's GPU wait is what orders its read). The two
 * inputs carry OPPOSITE patterns and alternate, the woven output comes back as
 * an XrWeaveOutputDmabufDXR (imported with its explicit modifier) and every
 * frame is read back after waiting that frame's XrWeaveOutputSyncDXR release
 * sync_file ON THE GPU, then checked against that frame's parity.
 * --no-release-wait skips that wait: the negative control, which must FAIL.
 * --linear forces LINEAR inputs.
 * --hw2d-at=N / --hw3d-at=N request the 2D / 3D hardware state at frame N of
 * the long run (run several copies to test that one window's 2D request leaves
 * the lens on for the others). "timing:" lines report window creation time and
 * the submit turnaround.
 *
 * --span2d (#1654 on the service path): the off-panel part of the window must
 * come back FLAT 2D (one view of the input, in register with the window), the
 * on-panel part still woven. The probe reads the panel's desktop rect through
 * XR_DXR_display_info, re-binds the window geometry straddling the panel's
 * left edge, straddling its bottom edge, wholly off it and back on, and checks
 * pixels in each (batch + v4 overlay), then the v6 N-view layout straddling.
 *
 * --flat-regions (spec v8 on desktop Linux): the caller's flat regions must
 * come back FLAT — input-equal, the page pixels 1:1 — and everything else
 * woven. A per-submit XrWeaveSubmitFlatRegionsDXR over a "popup" drawn into
 * the page on top of a 3D rect; a sticky xrWeaveSetScreenFlatRegionsDXR latch
 * (screen-absolute, one rect partly outside the window to exercise the clip);
 * both composed; the latch cleared (all woven again); and a v6 N-view submit
 * whose flat half comes back as the centre view.
 *
 * --windows (XR_DXR_weave spec v27, ADR-067: several weave windows of one
 * session): two XrWeaveWindowDXR of different sizes are woven in turn with
 * opposite patterns that flip every round, and each must come back in its own
 * output, by size and by pixels. Then the rules: a bind and a submit that name
 * no window are refused, a submit of no rect reports FLAT_EMPTY, the window
 * after XR_WEAVE_MAX_WINDOWS_DXR is refused, a destroyed window's handle is
 * dead while the other window keeps weaving. Run the SERVICE with
 * DXR_WEAVE_MULTI_WINDOW=1; its log names the window that writes the screen's
 * 3D-area mask ("writes the screen's 3D-area mask").
 *
 * --windows-locate[=SECONDS] (spec v27: the session that locates need not be
 * the one that weaves): the same two window objects, by the same handles, are
 * created and never submitted; the probe locates views for each of them for
 * SECONDS (default 6). Run it FIRST and a `--windows` copy while it runs: the
 * service log must then say, for this client's windows, "the viewer for its
 * locates is read from another session's window" while the other copy weaves
 * and "answered by its own session again" after it left. The probe itself only
 * checks that every locate succeeds and keeps its window's frame.
 *
 * --lift (XR_DXR_lift §6, ADR-053 P5 step C; the twin of the macOS probe's
 * --lift): after the stage-A checks above, rect A holds a 2D frame (left half
 * red, right half blue) flagged "lift me" on a spec-3 SBS stream
 * (xrCreateLiftStreamDXR), with the browser's options (convergence AUTO,
 * strength 1, inpaint, TRACKED, viewCount 2), for 90 submits. Woven as SBS the
 * quarter point would read magenta (red left eye, blue right eye); lifted (flat
 * until the first result, then the stream's views) it reads red; rect B (not
 * lifted) stays cyan. For the lift leg the window is re-bound with rect A's
 * centre on the panel's centre (XR_DXR_display_info), the on-axis geometry the
 * macOS probe gets by binding no geometry: TRACKED viewpoints are the eyes
 * rebased to the rect, so an off-axis rect is lifted with a large (correct)
 * shift that moves the quarter point onto the blue half. The window goes back
 * to the stage-A origin afterwards. Run the SERVICE with
 * DXR_CONV_SIM_CONVERSION_ENABLE=1 (a provider) and XRT_LOG=info: the red reads
 * the same flat or woven, so the service log's "lift rect: stream ... snapshot"
 * / "... woven" lines are what prove a result. --service-log=PATH greps them
 * (snapshot + woven required).
 *
 * --cursor (XR_DXR_cursor_depth v10, ADR-046 Amendment 6: the weave-rect
 * cursor on the Linux engine, without a browser): after the stage-A checks,
 * rects A and B hold a flat dark page and every submit chains
 * XrCursorDepthWeaveRequestDXR with the pointer scripted at rect A's centre
 * (sampleUV) and a synthetic content disparity, the sprite a generated 32 x 32
 * white square handed over as the TEXTURE carrier (a stage-A OPAQUE_FD image).
 * Under the anaglyph weave the left view's copy reads RED and the right view's
 * CYAN, so the woven output shows the sprite's disparity and its sign:
 *   1. FRONT_ONLY over content BEHIND the glass (+60 px): nothing drawn,
 *      drawnRectMask 0 (the OS cursor stays);
 *   2. FRONT_ONLY over content IN FRONT (-60 px): drawn, CROSSED (the red
 *      copy right of the cyan one), drawnRectMask bit 0, drawnBounds set;
 *   3. the v9 BOTH range over content BEHIND (+60 px): drawn, UNCROSSED;
 *   4. the runtime's default look (sprite DEFAULT) in front: drawn.
 * --cursor-dmabuf is the same run with the sprite handed over as a DMA-BUF
 * (driver-picked modifier) described by XrCursorDepthWeaveSpriteDmabufDescDXR,
 * the carrier a browser uses, while the input stays an OPAQUE_FD. The
 * descriptor is chained FIRST on the submit, before the rects and the request:
 * the runtime finds it by its type, wherever it sits.
 * The pointer must come from the caller: automatic on Wayland; on an X11
 * session start the SERVICE with DXR_WEAVE_CURSOR_POINTER=caller (it would
 * read the real pointer otherwise). The service's capture trigger
 * ($TMPDIR/displayxr_atlas_trigger.weave_probe_vk_linux) shows the sprite in
 * both tiles of the pre-weave atlas.
 *
 * Run, against a dev service started with sim_display as its only component.
 * On a desktop box (an installed runtime, a Wayland session) use the helper:
 * it gives the pair a runtime dir of its own for the IPC socket, keeps the
 * Wayland and D-Bus addresses reachable from it, and isolates the plug-ins
 * (docs/getting-started/building.md, "A dev service beside an installed
 * runtime", says why each step is needed):
 *   ./scripts/run_dev_service_linux.sh &          # add --no-session-bus to keep it off the session bus
 *   SVC=$!
 *   . "$XDG_RUNTIME_DIR/dxr-dev/client.env"       # the client's half, in this shell
 *   build/run_weave_probe_vk_linux.sh --service-pid=$SVC [--cursor | --cursor-dmabuf | ...]
 * In a container or on a box with nothing installed and no session (CI), the
 * short form is enough:
 *   XRT_PLUGIN_SEARCH_PATH=build/_plugins build/src/xrt/targets/service/displayxr-service &
 *   XRT_FORCE_MODE=ipc XR_RUNTIME_JSON=build/openxr_displayxr-dev.json \
 *     ./weave_probe_vk_linux --service-pid=$!
 * The probe asserts anaglyph colours (sim_display's default output) and takes
 * the panel from XR_DXR_display_info, so sim_display may adopt the box's real
 * panel: nothing needs pinning to 1920x1080.
 */

#include <vulkan/vulkan.h>

#define XR_USE_GRAPHICS_API_VULKAN 1
#include <openxr/XR_DXR_cursor_depth.h>
#include <openxr/XR_DXR_display_info.h>
#include <openxr/XR_DXR_lift.h>
#include <openxr/XR_DXR_view_rig.h>
#include <openxr/XR_DXR_weave.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>

// The dma-buf transport calls, shared with weave/weave_present_vk_linux.
#include "weave_dmabuf_vk.h"

#include <dirent.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#define LOG(...)                                                                                                       \
	do {                                                                                                           \
		fprintf(stderr, "[weave_probe] " __VA_ARGS__);                                                         \
		fprintf(stderr, "\n");                                                                                 \
	} while (0)

#define XR_CHECK(call)                                                                                                 \
	do {                                                                                                           \
		XrResult _r = (call);                                                                                  \
		if (XR_FAILED(_r)) {                                                                                   \
			LOG("FAILED %s -> %d", #call, (int)_r);                                                        \
			return 1;                                                                                      \
		}                                                                                                      \
	} while (0)

#define VK_CHECK_B(call)                                                                                               \
	do {                                                                                                           \
		VkResult _v = (call);                                                                                  \
		if (_v != VK_SUCCESS) {                                                                                \
			LOG("FAILED %s -> %d", #call, (int)_v);                                                        \
			return false;                                                                                  \
		}                                                                                                      \
	} while (0)

// Window-client-sized input (the v3 batch contract) + the two weaved rects.
static const uint32_t kWinW = 1280;
static const uint32_t kWinH = 720;
static const XrRect2Di kRectA = {{100, 100}, {320, 180}};
static const XrRect2Di kRectB = {{700, 400}, {400, 200}};
// v4 overlay: an opaque magenta bar in a gap that overlaps neither rect.
static const XrRect2Di kOverlayBar = {{200, 30}, {800, 40}};
// A fake on-screen origin for the bound window (fed to the DP phase slot).
static XrOffset2Di kWinOrigin = {64, 48}; // --bind-origin=X,Y overrides it
// --hw2d-at=N / --hw3d-at=N: call xrRequestDisplayModeDXR(2D / 3D) before frame N of the
// long run. With several probe copies this is the per-window lens-vote test: one copy asks
// for 2D while the others still want 3D, and the lens must stay on (#3059 R0).
static int g_hw2d_at = -1;
static int g_hw3d_at = -1;

//! Wall clock in milliseconds (CLOCK_REALTIME), so lines from several probe copies line up.
static double
probe_now_ms(void)
{
	struct timespec ts;
	timespec_get(&ts, TIME_UTC);
	return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

// --bind-logical=LX,LY,SCALE: chain an XrWeaveWindowLogicalOriginDXR (v12) on the first bind.
static bool g_bind_logical = false;
// Exact pixel checks (a rect's centre is one view's colour) hold only for the
// reference display processor, sim-display. A real interlacing weave mixes the
// subpixels of every view into each output pixel, so on any other display the
// colour checks are skipped with a log line (the dumps are still written).
static bool g_exact_pixels = true;
static XrOffset2Di g_bind_logical_origin = {0, 0};
static float g_bind_logical_scale = 0.0f;
// --move-to=X,Y,LX,LY,SCALE (repeatable, up to 4; #2218 item 6): re-bind the window
// there (device origin + v12 logical origin) during the main submit loop, at evenly
// spaced frames — a present-owner moved across screens within ONE session, so the
// service's per-screen DP resolution is exercised live. The final output is still
// checked as usual (it is woven at the last position).
struct probe_move
{
	XrOffset2Di origin;
	XrOffset2Di logical;
	float scale;
};
static probe_move g_moves[4];
static int g_move_count = 0;

static const VkFormat kFormat = VK_FORMAT_B8G8R8A8_UNORM;
static const VkImageUsageFlags kUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

struct Vk
{
	VkInstance instance = VK_NULL_HANDLE;
	VkPhysicalDevice phys = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	VkQueue queue = VK_NULL_HANDLE;
	uint32_t qfi = 0;
	VkCommandPool pool = VK_NULL_HANDLE;
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	VkFence fence = VK_NULL_HANDLE;
	PFN_vkGetMemoryFdKHR get_memory_fd = nullptr;
	VkPhysicalDeviceMemoryProperties mem_props = {};
};

struct Image
{
	VkImage image = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	uint32_t w = 0, h = 0;
	int fd = -1; //!< Exported OPAQUE_FD (inputs only); the probe keeps it for the whole run.
};

struct Buffer
{
	VkBuffer buffer = VK_NULL_HANDLE;
	VkDeviceMemory memory = VK_NULL_HANDLE;
	void *map = nullptr;
	VkDeviceSize size = 0;
};

static int
count_fds(long pid)
{
	char path[64];
	if (pid <= 0) {
		snprintf(path, sizeof(path), "/proc/self/fd");
	} else {
		snprintf(path, sizeof(path), "/proc/%ld/fd", pid);
	}
	DIR *d = opendir(path);
	if (d == nullptr) {
		return -1;
	}
	int n = 0;
	while (struct dirent *e = readdir(d)) {
		if (e->d_name[0] != '.') {
			n++;
		}
	}
	closedir(d);
	return n - (pid <= 0 ? 1 : 0); // our own opendir fd
}

static bool
find_memory_type(const Vk &vk, uint32_t bits, VkMemoryPropertyFlags want, uint32_t *out)
{
	for (uint32_t i = 0; i < vk.mem_props.memoryTypeCount; i++) {
		if ((bits & (1u << i)) && (vk.mem_props.memoryTypes[i].propertyFlags & want) == want) {
			*out = i;
			return true;
		}
	}
	return false;
}

static bool
create_buffer(Vk &vk, VkDeviceSize size, Buffer &out)
{
	VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = size;
	bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VK_CHECK_B(vkCreateBuffer(vk.device, &bci, nullptr, &out.buffer));
	VkMemoryRequirements req;
	vkGetBufferMemoryRequirements(vk.device, out.buffer, &req);
	uint32_t type = 0;
	if (!find_memory_type(vk, req.memoryTypeBits,
	                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &type)) {
		LOG("no host-visible memory type");
		return false;
	}
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	mai.allocationSize = req.size;
	mai.memoryTypeIndex = type;
	VK_CHECK_B(vkAllocateMemory(vk.device, &mai, nullptr, &out.memory));
	VK_CHECK_B(vkBindBufferMemory(vk.device, out.buffer, out.memory, 0));
	VK_CHECK_B(vkMapMemory(vk.device, out.memory, 0, VK_WHOLE_SIZE, 0, &out.map));
	out.size = size;
	return true;
}

static void
destroy_buffer(Vk &vk, Buffer &b)
{
	if (b.map != nullptr) {
		vkUnmapMemory(vk.device, b.memory);
	}
	vkDestroyBuffer(vk.device, b.buffer, nullptr);
	vkFreeMemory(vk.device, b.memory, nullptr);
	b = Buffer{};
}

static VkImageCreateInfo
contract_image_info(uint32_t w, uint32_t h, const VkExternalMemoryImageCreateInfo *ext)
{
	VkImageCreateInfo ici = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.pNext = ext;
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = kFormat;
	ici.extent = {w, h, 1};
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = kUsage;
	ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	return ici;
}

//! Exportable OPAQUE_FD image per the stage-A contract; exports ONE fd.
static bool
create_exported_image(Vk &vk, uint32_t w, uint32_t h, Image &out)
{
	VkExternalMemoryImageCreateInfo ext = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
	ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
	VkImageCreateInfo ici = contract_image_info(w, h, &ext);
	VK_CHECK_B(vkCreateImage(vk.device, &ici, nullptr, &out.image));
	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(vk.device, out.image, &req);
	uint32_t type = 0;
	if (!find_memory_type(vk, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type)) {
		LOG("no device-local memory type");
		return false;
	}
	VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
	ded.image = out.image;
	VkExportMemoryAllocateInfo exp = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO};
	exp.pNext = &ded;
	exp.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	mai.pNext = &exp;
	mai.allocationSize = req.size;
	mai.memoryTypeIndex = type;
	VK_CHECK_B(vkAllocateMemory(vk.device, &mai, nullptr, &out.memory));
	VK_CHECK_B(vkBindImageMemory(vk.device, out.image, out.memory, 0));
	VkMemoryGetFdInfoKHR gfi = {VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR};
	gfi.memory = out.memory;
	gfi.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
	VK_CHECK_B(vk.get_memory_fd(vk.device, &gfi, &out.fd));
	out.w = w;
	out.h = h;
	return true;
}

//! Import the service's woven output (OPAQUE_FD, identical parameters). Consumes @p fd on success.
static bool
import_output_image(Vk &vk, int fd, uint32_t w, uint32_t h, Image &out)
{
	VkExternalMemoryImageCreateInfo ext = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO};
	ext.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
	VkImageCreateInfo ici = contract_image_info(w, h, &ext);
	VK_CHECK_B(vkCreateImage(vk.device, &ici, nullptr, &out.image));
	VkMemoryRequirements req;
	vkGetImageMemoryRequirements(vk.device, out.image, &req);
	uint32_t type = 0;
	if (!find_memory_type(vk, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &type)) {
		return false;
	}
	VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
	ded.image = out.image;
	VkImportMemoryFdInfoKHR imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
	imp.pNext = &ded;
	imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
	imp.fd = fd;
	VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
	mai.pNext = &imp;
	mai.allocationSize = req.size;
	mai.memoryTypeIndex = type;
	VK_CHECK_B(vkAllocateMemory(vk.device, &mai, nullptr, &out.memory));
	VK_CHECK_B(vkBindImageMemory(vk.device, out.image, out.memory, 0));
	out.w = w;
	out.h = h;
	return true;
}

static void
destroy_image(Vk &vk, Image &img)
{
	vkDestroyImage(vk.device, img.image, nullptr);
	vkFreeMemory(vk.device, img.memory, nullptr);
	if (img.fd >= 0) {
		close(img.fd);
	}
	img = Image{};
}

static bool
begin_cmd(Vk &vk)
{
	VK_CHECK_B(vkResetCommandBuffer(vk.cmd, 0));
	VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	VK_CHECK_B(vkBeginCommandBuffer(vk.cmd, &bi));
	return true;
}

static bool
submit_and_wait(Vk &vk)
{
	VK_CHECK_B(vkEndCommandBuffer(vk.cmd));
	VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	si.commandBufferCount = 1;
	si.pCommandBuffers = &vk.cmd;
	VK_CHECK_B(vkQueueSubmit(vk.queue, 1, &si, vk.fence));
	VK_CHECK_B(vkWaitForFences(vk.device, 1, &vk.fence, VK_TRUE, 5ULL * 1000 * 1000 * 1000));
	VK_CHECK_B(vkResetFences(vk.device, 1, &vk.fence));
	return true;
}

static void
barrier(Vk &vk,
        VkImage image,
        VkImageLayout old_l,
        VkImageLayout new_l,
        VkAccessFlags src_a,
        VkAccessFlags dst_a,
        VkPipelineStageFlags src_s,
        VkPipelineStageFlags dst_s,
        uint32_t src_q = VK_QUEUE_FAMILY_IGNORED,
        uint32_t dst_q = VK_QUEUE_FAMILY_IGNORED)
{
	VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	b.srcAccessMask = src_a;
	b.dstAccessMask = dst_a;
	b.oldLayout = old_l;
	b.newLayout = new_l;
	b.srcQueueFamilyIndex = src_q;
	b.dstQueueFamilyIndex = dst_q;
	b.image = image;
	b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	vkCmdPipelineBarrier(vk.cmd, src_s, dst_s, 0, 0, nullptr, 0, nullptr, 1, &b);
}

//! Upload BGRA @p pixels into @p img and hand it to the service: GENERAL, released to EXTERNAL.
static bool
upload_and_release(Vk &vk, Image &img, const std::vector<uint8_t> &pixels)
{
	Buffer staging;
	if (!create_buffer(vk, pixels.size(), staging)) {
		return false;
	}
	memcpy(staging.map, pixels.data(), pixels.size());
	if (!begin_cmd(vk)) {
		return false;
	}
	barrier(vk, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
	        VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	VkBufferImageCopy region = {};
	region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.imageExtent = {img.w, img.h, 1};
	vkCmdCopyBufferToImage(vk.cmd, staging.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	barrier(vk, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
	        VK_ACCESS_TRANSFER_WRITE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
	// Queue-family release to the service (stage-A contract: GENERAL both sides).
	barrier(vk, img.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, 0,
	        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk.qfi, VK_QUEUE_FAMILY_EXTERNAL);
	bool ok = submit_and_wait(vk);
	destroy_buffer(vk, staging);
	return ok;
}

//! Read the woven output back (acquire from EXTERNAL, copy, release back).
static bool
readback(Vk &vk, Image &img, std::vector<uint8_t> &out)
{
	Buffer rb;
	if (!create_buffer(vk, (VkDeviceSize)img.w * img.h * 4, rb)) {
		return false;
	}
	if (!begin_cmd(vk)) {
		return false;
	}
	barrier(vk, img.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, 0, VK_ACCESS_TRANSFER_READ_BIT,
	        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_QUEUE_FAMILY_EXTERNAL, vk.qfi);
	VkBufferImageCopy region = {};
	region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.imageExtent = {img.w, img.h, 1};
	vkCmdCopyImageToBuffer(vk.cmd, img.image, VK_IMAGE_LAYOUT_GENERAL, rb.buffer, 1, &region);
	barrier(vk, img.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT, 0,
	        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vk.qfi, VK_QUEUE_FAMILY_EXTERNAL);
	bool ok = submit_and_wait(vk);
	if (ok) {
		out.assign((const uint8_t *)rb.map, (const uint8_t *)rb.map + rb.size);
	}
	destroy_buffer(vk, rb);
	return ok;
}

static void
put_px(std::vector<uint8_t> &px, uint32_t w, int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a = 0xFF)
{
	uint8_t *p = px.data() + ((size_t)y * w + (size_t)x) * 4;
	p[0] = b;
	p[1] = g;
	p[2] = r;
	p[3] = a;
}

static void
fill_sbs_rect(std::vector<uint8_t> &px, uint32_t w, const XrRect2Di &r, uint8_t left_lum, uint8_t right_lum)
{
	int half = r.extent.width / 2;
	for (int y = r.offset.y; y < r.offset.y + r.extent.height; y++) {
		for (int x = r.offset.x; x < r.offset.x + r.extent.width; x++) {
			uint8_t lum = (x - r.offset.x) < half ? left_lum : right_lum;
			put_px(px, w, x, y, lum, lum, lum);
		}
	}
}

static void
sample(const std::vector<uint8_t> &px, uint32_t w, int x, int y, uint8_t *r, uint8_t *g, uint8_t *b, uint8_t *a)
{
	const uint8_t *p = px.data() + ((size_t)y * w + (size_t)x) * 4;
	*b = p[0];
	*g = p[1];
	*r = p[2];
	*a = p[3];
}

static void
dump_ppm(const std::vector<uint8_t> &px, uint32_t w, uint32_t h, const std::string &path)
{
	FILE *f = fopen(path.c_str(), "wb");
	if (f == nullptr) {
		return;
	}
	fprintf(f, "P6\n%u %u\n255\n", w, h);
	for (size_t i = 0; i < (size_t)w * h; i++) {
		uint8_t rgb[3] = {px[i * 4 + 2], px[i * 4 + 1], px[i * 4 + 0]};
		fwrite(rgb, 1, 3, f);
	}
	fclose(f);
	LOG("dumped woven output -> %s (%ux%u)", path.c_str(), w, h);
}

static void
split_exts(const std::string &s, std::vector<std::string> &storage)
{
	size_t start = 0;
	for (size_t i = 0; i <= s.size(); i++) {
		if (i == s.size() || s[i] == ' ' || s[i] == '\0') {
			if (i > start) {
				storage.push_back(s.substr(start, i - start));
			}
			start = i + 1;
		}
	}
}

static void
barrier_cmd(VkCommandBuffer cmd,
            VkImage image,
            VkImageLayout old_l,
            VkImageLayout new_l,
            VkAccessFlags src_a,
            VkAccessFlags dst_a,
            VkPipelineStageFlags src_s,
            VkPipelineStageFlags dst_s)
{
	VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
	b.srcAccessMask = src_a;
	b.dstAccessMask = dst_a;
	b.oldLayout = old_l;
	b.newLayout = new_l;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	vkCmdPipelineBarrier(cmd, src_s, dst_s, 0, 0, nullptr, 0, nullptr, 1, &b);
}

/*
 *
 * Stage B (--dmabuf): dma-buf inputs with DRM format modifiers, sync_file
 * acquire / release fences, the woven output as a typed dma-buf.
 *
 * The export / import / fence calls live in weave/common/weave_dmabuf_vk.h,
 * shared with the windowed present-owner weave_present_vk_linux.
 *
 */

//! Per-frame recording state of the dma-buf mode: one upload cmd (signals the
//! acquire semaphore) and one readback cmd, each with its own fence.
struct DmabufCtx
{
	Vk *vk = nullptr;
	WeaveDmabufDevice dev;
	VkCommandBuffer up_cmd = VK_NULL_HANDLE, rb_cmd = VK_NULL_HANDLE;
	VkFence up_fence = VK_NULL_HANDLE, rb_fence = VK_NULL_HANDLE;
	bool up_pending = false;
	VkSemaphore acq_sem = VK_NULL_HANDLE; //!< exportable SYNC_FD, signalled by the upload
	VkSemaphore rel_sem = VK_NULL_HANDLE; //!< the service's release sync_file is imported here
};

static bool
begin(VkCommandBuffer cmd)
{
	VK_CHECK_B(vkResetCommandBuffer(cmd, 0));
	VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
	bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	VK_CHECK_B(vkBeginCommandBuffer(cmd, &bi));
	return true;
}

/*!
 * "Render" @p img (a staging copy — the probe's stand-in for a GPU producer)
 * and hand it to the service: acquire from FOREIGN (after the first frame),
 * copy, release to FOREIGN in GENERAL, signal acq_sem, and export it as the
 * acquire sync_file — WITHOUT a CPU wait, so the service's GPU wait is what
 * orders its read after this write. @p out_fd is the fence (-1 if @p fence is false).
 */
static bool
dmabuf_upload(DmabufCtx &c, DmabufImage &img, const Buffer &staging, bool fence, int *out_fd)
{
	Vk &vk = *c.vk;
	*out_fd = -1;
	if (c.up_pending) {
		VK_CHECK_B(vkWaitForFences(vk.device, 1, &c.up_fence, VK_TRUE, 5ULL * 1000 * 1000 * 1000));
		VK_CHECK_B(vkResetFences(vk.device, 1, &c.up_fence));
		c.up_pending = false;
	}
	if (!begin(c.up_cmd)) {
		return false;
	}
	if (img.owned_by_us) {
		barrier_cmd(c.up_cmd, img.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
		            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	} else {
		weave_foreign_barrier(c.up_cmd, vk.qfi, img.image, true, VK_IMAGE_LAYOUT_GENERAL,
		                      VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
		                      VK_PIPELINE_STAGE_TRANSFER_BIT);
	}
	VkBufferImageCopy region = {};
	region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.imageExtent = {img.w, img.h, 1};
	vkCmdCopyBufferToImage(c.up_cmd, staging.buffer, img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
	weave_foreign_barrier(c.up_cmd, vk.qfi, img.image, false, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                      VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	img.owned_by_us = false;
	VK_CHECK_B(vkEndCommandBuffer(c.up_cmd));
	VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	si.commandBufferCount = 1;
	si.pCommandBuffers = &c.up_cmd;
	si.signalSemaphoreCount = fence ? 1 : 0;
	si.pSignalSemaphores = &c.acq_sem;
	VK_CHECK_B(vkQueueSubmit(vk.queue, 1, &si, c.up_fence));
	c.up_pending = true;
	if (fence) {
		VkSemaphoreGetFdInfoKHR gi = {VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR};
		gi.semaphore = c.acq_sem;
		gi.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
		VK_CHECK_B(c.dev.get_sem_fd(vk.device, &gi, out_fd));
	} else {
		// No acquire fence on this submit: honour the v9 contract instead.
		VK_CHECK_B(vkWaitForFences(vk.device, 1, &c.up_fence, VK_TRUE, 5ULL * 1000 * 1000 * 1000));
		VK_CHECK_B(vkResetFences(vk.device, 1, &c.up_fence));
		c.up_pending = false;
	}
	return true;
}

/*!
 * Read the woven output back: wait the release sync_file ON THE GPU (import
 * into rel_sem, waited by the readback submit) unless @p release_fd is -1,
 * acquire from FOREIGN, copy, release back. @p release_fd is consumed.
 */
static bool
dmabuf_readback(DmabufCtx &c, DmabufImage &img, Buffer &rb, int release_fd)
{
	Vk &vk = *c.vk;
	bool wait = false;
	if (release_fd >= 0) {
		VkImportSemaphoreFdInfoKHR ii = {VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR};
		ii.semaphore = c.rel_sem;
		ii.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
		ii.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
		ii.fd = release_fd;
		if (c.dev.import_sem_fd(vk.device, &ii) != VK_SUCCESS) {
			close(release_fd);
			LOG("FAIL: release sync_file import");
			return false;
		}
		wait = true; // Vulkan owns release_fd now
	}
	if (!begin(c.rb_cmd)) {
		return false;
	}
	weave_foreign_barrier(c.rb_cmd, vk.qfi, img.image, true, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
	                      VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	VkBufferImageCopy region = {};
	region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.imageExtent = {img.w, img.h, 1};
	vkCmdCopyImageToBuffer(c.rb_cmd, img.image, VK_IMAGE_LAYOUT_GENERAL, rb.buffer, 1, &region);
	weave_foreign_barrier(c.rb_cmd, vk.qfi, img.image, false, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
	                      VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
	VK_CHECK_B(vkEndCommandBuffer(c.rb_cmd));
	const VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
	VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
	si.waitSemaphoreCount = wait ? 1 : 0;
	si.pWaitSemaphores = &c.rel_sem;
	si.pWaitDstStageMask = &stage;
	si.commandBufferCount = 1;
	si.pCommandBuffers = &c.rb_cmd;
	VK_CHECK_B(vkQueueSubmit(vk.queue, 1, &si, c.rb_fence));
	VK_CHECK_B(vkWaitForFences(vk.device, 1, &c.rb_fence, VK_TRUE, 5ULL * 1000 * 1000 * 1000));
	VK_CHECK_B(vkResetFences(vk.device, 1, &c.rb_fence));
	return true;
}

//! Fill a staging buffer with a window-sized squeezed-SBS input in @p fourcc byte order.
static void
fill_input(Buffer &b, uint32_t fourcc, bool swapped)
{
	std::vector<uint8_t> px((size_t)kWinW * kWinH * 4);
	for (uint32_t y = 0; y < kWinH; y++) {
		for (uint32_t x = 0; x < kWinW; x++) {
			put_px(px, kWinW, (int)x, (int)y, 32, 32, 32);
		}
	}
	// parity 0: A red, B cyan; parity 1: swapped — so a stale output reads as the other parity.
	fill_sbs_rect(px, kWinW, kRectA, swapped ? 0x00 : 0xFF, swapped ? 0xFF : 0x00);
	fill_sbs_rect(px, kWinW, kRectB, swapped ? 0xFF : 0x00, swapped ? 0x00 : 0xFF);
	if (fourcc == kWeaveFourccABGR8888) {
		for (size_t i = 0; i < px.size(); i += 4) {
			std::swap(px[i + 0], px[i + 2]); // BGRA -> RGBA byte order
		}
	}
	memcpy(b.map, px.data(), px.size());
}

/*
 * Resize race: a STALE v4 overlay (the producer has not reallocated it after a
 * window resize, so it is the OLD window's size) must be IGNORED for the frame
 * — the content woven as if no overlay were chained — not refused, and not
 * stretched over the output (the runtime's post-weave blend did that: a black
 * margin and misplaced 2D). The stale overlay is opaque GREEN everywhere, so
 * any composite of it shows up as green at every probe point; the window-sized
 * overlay is the magenta bar, which must come back once the overlay matches.
 */
static const uint32_t kStaleW = 960;
static const uint32_t kStaleH = 540;

//! Opaque green over the whole @p w x @p h buffer (BGRA, premul == straight).
static std::vector<uint8_t>
stale_overlay_pixels(uint32_t w, uint32_t h)
{
	std::vector<uint8_t> px((size_t)w * h * 4);
	for (uint32_t y = 0; y < h; y++) {
		for (uint32_t x = 0; x < w; x++) {
			put_px(px, w, (int)x, (int)y, 0, 230, 0, 255);
		}
	}
	return px;
}

/*!
 * One readback of the resize-race case: rect A woven (@p a_red: red, else
 * cyan), no green anywhere sampled, the gap transparent, and the bar magenta
 * iff @p want_bar (else transparent: nothing composited there).
 */
static bool
stale_check(const std::vector<uint8_t> &px, uint32_t w, bool a_red, bool want_bar, const char *what)
{
	uint8_t ar, ag, ab, aa, vr, vg, vb, va, gr, gg, gb, ga;
	sample(px, w, kRectA.offset.x + kRectA.extent.width / 2, kRectA.offset.y + kRectA.extent.height / 2, &ar, &ag,
	       &ab, &aa);
	sample(px, w, kOverlayBar.offset.x + kOverlayBar.extent.width / 2,
	       kOverlayBar.offset.y + kOverlayBar.extent.height / 2, &vr, &vg, &vb, &va);
	sample(px, w, 10, 10, &gr, &gg, &gb, &ga);
	auto green = [](uint8_t r, uint8_t g, uint8_t b) { return g > 150 && r < 80 && b < 80; };
	const bool a_ok = a_red ? (ar > 150 && ag < 80 && ab < 80) : (ar < 80 && ag > 150 && ab > 150);
	const bool no_green = !green(ar, ag, ab) && !green(vr, vg, vb) && !green(gr, gg, gb);
	const bool bar_magenta = vr > 150 && vb > 150 && vg < 80 && va > 200;
	const bool bar_ok = want_bar ? bar_magenta : (!bar_magenta && va < 40);
	const bool gap_ok = ga < 40;
	const bool ok = a_ok && no_green && bar_ok && gap_ok;
	LOG("stale overlay: %s: rectA (%u,%u,%u) bar (%u,%u,%u,a=%u) gap (%u,%u,%u,a=%u) want %s, bar %s -> %s", what,
	    ar, ag, ab, vr, vg, vb, va, gr, gg, gb, ga, a_red ? "red" : "cyan", want_bar ? "MAGENTA" : "absent",
	    ok ? "OK" : "WRONG");
	return ok;
}

/*!
 * The whole --dmabuf run. Two window-sized inputs (input[0] ARGB8888 = BGRA
 * bytes, input[1] ABGR8888 = RGBA bytes, so both fourcc mappings are exercised)
 * carry OPPOSITE patterns; they alternate per frame, each frame is re-rendered
 * into and handed over with a live acquire sync_file, and each frame's woven
 * output is read back after waiting that frame's release sync_file and checked
 * against that frame's parity. Without the release wait (--no-release-wait) a
 * readback that runs ahead of the weave sees the previous frame's parity.
 */
static bool
run_dmabuf(Vk &vk,
           XrSession session,
           PFN_xrWeaveSubmitDXR pfn_submit,
           int frames,
           long service_pid,
           bool release_wait,
           bool force_linear,
           const std::string &dump_dir)
{
	DmabufCtx c;
	c.vk = &vk;
	if (!c.dev.load(vk.phys, vk.device)) {
		LOG("FAIL: dma-buf / sync_fd entry points unavailable on the probe device");
		return false;
	}
	{
		VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		cai.commandPool = vk.pool;
		cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cai.commandBufferCount = 1;
		vkAllocateCommandBuffers(vk.device, &cai, &c.up_cmd);
		vkAllocateCommandBuffers(vk.device, &cai, &c.rb_cmd);
		VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		vkCreateFence(vk.device, &fci, nullptr, &c.up_fence);
		vkCreateFence(vk.device, &fci, nullptr, &c.rb_fence);
		if (!weave_create_sync_fd_semaphore(vk.device, true, &c.acq_sem) ||
		    !weave_create_sync_fd_semaphore(vk.device, false, &c.rel_sem)) {
			return false;
		}
	}

	bool pass = true;
	DmabufImage input[2], overlay;
	Buffer staging[2], ov_staging, rb;
	const uint32_t fourcc[2] = {kWeaveFourccARGB8888, kWeaveFourccABGR8888};
	const VkFormat vkfmt[2] = {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM};
	for (int i = 0; i < 2; i++) {
		if (!weave_create_dmabuf_image(c.dev, kWinW, kWinH, vkfmt[i], fourcc[i], force_linear, input[i]) ||
		    !create_buffer(vk, (VkDeviceSize)kWinW * kWinH * 4, staging[i])) {
			LOG("FAIL: dma-buf input setup");
			return false;
		}
		fill_input(staging[i], fourcc[i], /*swapped*/ i == 1);
		LOG("input[%d]: dma-buf fd %d, fourcc %.4s, modifier 0x%016llx, stride %u", i, input[i].fd,
		    (const char *)&input[i].fourcc, (unsigned long long)input[i].modifier, input[i].stride);
	}
	if (!weave_create_dmabuf_image(c.dev, kWinW, kWinH, VK_FORMAT_B8G8R8A8_UNORM, kWeaveFourccARGB8888,
	                               force_linear, overlay) ||
	    !create_buffer(vk, (VkDeviceSize)kWinW * kWinH * 4, ov_staging) ||
	    !create_buffer(vk, (VkDeviceSize)kWinW * kWinH * 4, rb)) {
		LOG("FAIL: overlay / readback setup");
		return false;
	}
	{
		std::vector<uint8_t> ov_px((size_t)kWinW * kWinH * 4, 0);
		for (int y = kOverlayBar.offset.y; y < kOverlayBar.offset.y + kOverlayBar.extent.height; y++) {
			for (int x = kOverlayBar.offset.x; x < kOverlayBar.offset.x + kOverlayBar.extent.width; x++) {
				put_px(ov_px, kWinW, x, y, 230, 13, 230, 255);
			}
		}
		memcpy(ov_staging.map, ov_px.data(), ov_px.size());
		int unused = -1;
		if (!dmabuf_upload(c, overlay, ov_staging, false, &unused)) {
			return false;
		}
	}

	XrRect2Di rects[2] = {kRectA, kRectB};
	DmabufImage output;
	uint64_t last_fv = 0;
	int probe_fds_early = -1, svc_fds_early = -1;
	int bad_frames = 0, neg_release = 0, extra_out_fds = 0;
	uint64_t out_modifier = 0;
	for (int frame = 0; frame < frames; frame++) {
		const int k = frame & 1;
		int acq_fd = -1;
		if (!dmabuf_upload(c, input[k], staging[k], true, &acq_fd)) {
			LOG("FAIL: upload frame %d", frame);
			return false;
		}

		XrWeaveDmabufDescDXR in_desc = {(XrStructureType)XR_TYPE_WEAVE_DMABUF_DESC_DXR};
		weave_fill_dmabuf_desc(in_desc, input[k], dup(input[k].fd), (uint64_t)(k + 1)); // buffer-id keyed
		XrWeaveOverlayDmabufDescDXR ov_desc = {(XrStructureType)XR_TYPE_WEAVE_OVERLAY_DMABUF_DESC_DXR};
		weave_fill_overlay_desc(ov_desc, overlay, dup(overlay.fd), 0); // inode keyed
		XrWeaveSubmitSyncDXR sync = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_SYNC_DXR};
		sync.acquireFenceFd = acq_fd;
		XrWeaveSubmitOverlaysDXR ov = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_OVERLAYS_DXR};
		ov.rectCount = 0;
		XrWeaveSubmitRectsDXR batch = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_RECTS_DXR};
		batch.rectCount = 2;
		batch.rects = rects;
		// chain: submit -> batch -> ov -> in_desc -> ov_desc -> sync
		ov_desc.next = &sync;
		in_desc.next = &ov_desc;
		ov.next = &in_desc;
		batch.next = &ov;
		XrWeaveSubmitInfoDXR submit = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
		submit.next = &batch;
		submit.firstChunk = XR_TRUE;

		XrWeaveOutputSyncDXR out_sync = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_SYNC_DXR};
		XrWeaveOutputDmabufDXR out_dmabuf = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DMABUF_DXR};
		out_dmabuf.next = &out_sync;
		XrWeaveOutputDXR out = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DXR};
		out.next = &out_dmabuf;
		XrResult r = pfn_submit(session, &submit, &out);
		if (XR_FAILED(r)) {
			// Not XR_SUCCESS: every fd we passed is still ours.
			close(in_desc.fd);
			close(ov_desc.fd);
			close(acq_fd);
			LOG("FAIL: xrWeaveSubmitDXR (dma-buf) frame %d -> %d", frame, (int)r);
			return false;
		}
		if (out_dmabuf.fd >= 0) {
			if (output.image != VK_NULL_HANDLE) {
				extra_out_fds++;
				close(out_dmabuf.fd);
			} else {
				LOG("frame %d: woven output dma-buf fd %d %ux%u fourcc %.4s modifier 0x%016llx planes %u "
				    "offset %u stride %u size %llu",
				    frame, out_dmabuf.fd, out_dmabuf.width, out_dmabuf.height,
				    (const char *)&out_dmabuf.drmFourcc, (unsigned long long)out_dmabuf.drmModifier,
				    out_dmabuf.planeCount, out_dmabuf.offsets[0], out_dmabuf.strides[0],
				    (unsigned long long)out_dmabuf.size);
				out_modifier = out_dmabuf.drmModifier;
				if (!weave_import_dmabuf_output(c.dev, out_dmabuf, output)) {
					close(out_dmabuf.fd);
					LOG("FAIL: could not import the woven dma-buf through its descriptor");
					return false;
				}
			}
		}
		if (output.image == VK_NULL_HANDLE) {
			LOG("FAIL: frame %d: no woven dma-buf yet", frame);
			if (out_sync.releaseFenceFd >= 0) {
				close(out_sync.releaseFenceFd);
			}
			return false;
		}
		if (out_sync.releaseFenceFd < 0) {
			neg_release++;
		}
		if (out.fenceValue <= last_fv) {
			LOG("FAIL: fenceValue not monotonic (%llu after %llu)", (unsigned long long)out.fenceValue,
			    (unsigned long long)last_fv);
			pass = false;
		}
		last_fv = out.fenceValue;
		if (frame == 0) {
			LOG("frame 0: woven %ux%u, release fence fd %d, fenceValue=%llu", out.width, out.height,
			    out_sync.releaseFenceFd, (unsigned long long)out.fenceValue);
		}

		int rel = out_sync.releaseFenceFd;
		if (!release_wait && rel >= 0) {
			close(rel); // negative control: read without waiting the weave
			rel = -1;
		}
		if (!dmabuf_readback(c, output, rb, rel)) {
			return false;
		}
		std::vector<uint8_t> px((const uint8_t *)rb.map, (const uint8_t *)rb.map + rb.size);
		uint8_t ar, ag, ab, aa, br, bg, bb, ba, vr, vg, vb, va, gr, gg, gb, ga;
		sample(px, kWinW, kRectA.offset.x + kRectA.extent.width / 2, kRectA.offset.y + kRectA.extent.height / 2,
		       &ar, &ag, &ab, &aa);
		sample(px, kWinW, kRectB.offset.x + kRectB.extent.width / 2, kRectB.offset.y + kRectB.extent.height / 2,
		       &br, &bg, &bb, &ba);
		sample(px, kWinW, kOverlayBar.offset.x + kOverlayBar.extent.width / 2,
		       kOverlayBar.offset.y + kOverlayBar.extent.height / 2, &vr, &vg, &vb, &va);
		sample(px, kWinW, 10, 10, &gr, &gg, &gb, &ga);
		auto red = [](uint8_t r, uint8_t g, uint8_t b) { return r > 150 && g < 80 && b < 80; };
		auto cyan = [](uint8_t r, uint8_t g, uint8_t b) { return r < 80 && g > 150 && b > 150; };
		const bool a_ok = k == 0 ? red(ar, ag, ab) : cyan(ar, ag, ab);
		const bool b_ok = k == 0 ? cyan(br, bg, bb) : red(br, bg, bb);
		const bool ov_ok = vr > 150 && vb > 150 && vg < 80 && va > 200;
		const bool gap_ok = ga < 40 && aa > 200;
		const bool ok = a_ok && b_ok && ov_ok && gap_ok;
		if (!ok) {
			if (bad_frames < 5) {
				LOG("frame %d (parity %d) WRONG: rectA (%u,%u,%u) rectB (%u,%u,%u) bar (%u,%u,%u,a=%u) "
				    "gap a=%u",
				    frame, k, ar, ag, ab, br, bg, bb, vr, vg, vb, va, ga);
			}
			bad_frames++;
		}
		if (frame == 0 || frame == 1) {
			LOG("frame %d (parity %d): rectA (%u,%u,%u) rectB (%u,%u,%u) bar (%u,%u,%u,a=%u) gap a=%u -> %s",
			    frame, k, ar, ag, ab, br, bg, bb, vr, vg, vb, va, ga, ok ? "OK" : "WRONG");
			if (frame == 0) {
				dump_ppm(px, kWinW, kWinH, dump_dir + "/weave_probe_linux_dmabuf_output.ppm");
			}
		}
		if (frame == 10) {
			probe_fds_early = count_fds(0);
			svc_fds_early = service_pid > 0 ? count_fds(service_pid) : -1;
		}
	}
	int probe_fds_late = count_fds(0);
	int svc_fds_late = service_pid > 0 ? count_fds(service_pid) : -1;
	LOG("dma-buf: %d frames, %d with a wrong pixel (release wait %s), release fd < 0 on %d frame(s), %d extra "
	    "output fd(s); output modifier 0x%016llx",
	    frames, bad_frames, release_wait ? "ON" : "OFF (negative control)", neg_release, extra_out_fds,
	    (unsigned long long)out_modifier);
	LOG("fd counts over %d frames: probe %d -> %d, service(pid %ld) %d -> %d", frames, probe_fds_early,
	    probe_fds_late, service_pid, svc_fds_early, svc_fds_late);
	if (probe_fds_late != probe_fds_early || svc_fds_late != svc_fds_early) {
		LOG("FAIL: fd count grew");
		pass = false;
	}
	if (neg_release > 0 || extra_out_fds > 0) {
		LOG("FAIL: release fd missing on %d frame(s) / %d unexpected output fd(s)", neg_release, extra_out_fds);
		pass = false;
	}
	if (bad_frames > 0) {
		LOG("%s: %d/%d frames had wrong pixels", release_wait ? "FAIL" : "negative control", bad_frames, frames);
		pass = false;
	}
	// ---- An overlay the service cannot import REFUSES the submit, and the
	// woven output is left exactly as the previous accepted submit left it
	// (the D3D11 service's rule; XR_DXR_weave.md §5d). A memfd is a valid fd
	// that is no dma-buf, so its import fails in the service and nowhere
	// earlier. The input carries the parity the NEXT frame would have, so an
	// engine that dropped the overlay and wove anyway shows up as a flipped
	// rect in the readback, not only as a success code.
	{
		const int last_k = (frames - 1) & 1;
		const int k = frames & 1;
		int acq_fd = -1;
		bool refuse_ok = dmabuf_upload(c, input[k], staging[k], true, &acq_fd);
		const int bogus = refuse_ok ? memfd_create("dxr-not-a-dmabuf", MFD_CLOEXEC) : -1;
		if (bogus >= 0 && ftruncate(bogus, (off_t)overlay.stride * overlay.h) != 0) {
			refuse_ok = false;
		}
		if (refuse_ok && bogus >= 0) {
			XrWeaveDmabufDescDXR in_desc = {(XrStructureType)XR_TYPE_WEAVE_DMABUF_DESC_DXR};
			weave_fill_dmabuf_desc(in_desc, input[k], dup(input[k].fd), (uint64_t)(k + 1));
			XrWeaveOverlayDmabufDescDXR ov_desc = {(XrStructureType)XR_TYPE_WEAVE_OVERLAY_DMABUF_DESC_DXR};
			weave_fill_overlay_desc(ov_desc, overlay, dup(bogus), 0);
			XrWeaveSubmitSyncDXR sync = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_SYNC_DXR};
			sync.acquireFenceFd = acq_fd;
			XrWeaveSubmitOverlaysDXR ov = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_OVERLAYS_DXR};
			XrWeaveSubmitRectsDXR batch = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_RECTS_DXR};
			batch.rectCount = 2;
			batch.rects = rects;
			ov_desc.next = &sync;
			in_desc.next = &ov_desc;
			ov.next = &in_desc;
			batch.next = &ov;
			XrWeaveSubmitInfoDXR submit = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
			submit.next = &batch;
			submit.firstChunk = XR_TRUE;
			XrWeaveOutputSyncDXR out_sync = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_SYNC_DXR};
			XrWeaveOutputDmabufDXR out_dmabuf = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DMABUF_DXR};
			out_dmabuf.next = &out_sync;
			XrWeaveOutputDXR out = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DXR};
			out.next = &out_dmabuf;
			const XrResult r = pfn_submit(session, &submit, &out);
			if (XR_SUCCEEDED(r)) {
				// The runtime owns what we passed; close only what it handed back.
				if (out_dmabuf.fd >= 0) {
					close(out_dmabuf.fd);
				}
				int rel = out_sync.releaseFenceFd;
				if (!dmabuf_readback(c, output, rb, rel)) {
					return false;
				}
				LOG("FAIL: a submit whose overlay cannot be imported was ACCEPTED (the overlay was dropped "
				    "and the frame woven anyway)");
				pass = false;
			} else {
				close(in_desc.fd);
				close(ov_desc.fd);
				close(acq_fd);
				// No release fence: nothing was submitted. The output must still be
				// the last accepted frame's (parity last_k).
				if (!dmabuf_readback(c, output, rb, -1)) {
					return false;
				}
				std::vector<uint8_t> px((const uint8_t *)rb.map, (const uint8_t *)rb.map + rb.size);
				uint8_t ar, ag, ab, aa;
				sample(px, kWinW, kRectA.offset.x + kRectA.extent.width / 2,
				       kRectA.offset.y + kRectA.extent.height / 2, &ar, &ag, &ab, &aa);
				const bool red_a = ar > 150 && ag < 80 && ab < 80;
				const bool cyan_a = ar < 80 && ag > 150 && ab > 150;
				const bool untouched = last_k == 0 ? red_a : cyan_a;
				LOG("unreadable overlay: submit refused (%d); woven output %s (rectA %u,%u,%u, last parity %d)",
				    (int)r, untouched ? "UNTOUCHED" : "CHANGED", ar, ag, ab, last_k);
				if (!untouched) {
					LOG("FAIL: the refused submit touched the woven output");
					pass = false;
				}
			}
		} else {
			if (acq_fd >= 0) {
				close(acq_fd);
			}
			LOG("FAIL: unreadable-overlay case setup");
			pass = false;
		}
		if (bogus >= 0) {
			close(bogus);
		}
	}

	// ---- Resize race: a STALE overlay (declared 960x540 under a 1280x720
	// window) is ignored for its frames — accepted, woven, nothing of it
	// composited — and the window-sized overlay that follows (declared
	// "unchanged", v14: the runtime must not pass that on after ignored
	// frames) is composited again. See stale_check.
	{
		DmabufImage stale;
		Buffer stale_staging;
		bool sok = weave_create_dmabuf_image(c.dev, kStaleW, kStaleH, VK_FORMAT_B8G8R8A8_UNORM,
		                                     kWeaveFourccARGB8888, force_linear, stale) &&
		           create_buffer(vk, (VkDeviceSize)kStaleW * kStaleH * 4, stale_staging);
		int unused = -1;
		if (sok) {
			const std::vector<uint8_t> spx = stale_overlay_pixels(kStaleW, kStaleH);
			memcpy(stale_staging.map, spx.data(), spx.size());
			sok = dmabuf_upload(c, stale, stale_staging, false, &unused);
		}
		// step 0, 1: stale (two frames: one WARN, not one per frame); step 2: matching again.
		for (int step = 0; sok && step < 3; step++) {
			const bool use_stale = step < 2;
			const int k = (frames + 1 + step) & 1;
			int acq_fd = -1;
			if (!dmabuf_upload(c, input[k], staging[k], true, &acq_fd)) {
				sok = false;
				break;
			}
			DmabufImage &ovimg = use_stale ? stale : overlay;
			XrWeaveDmabufDescDXR in_desc = {(XrStructureType)XR_TYPE_WEAVE_DMABUF_DESC_DXR};
			weave_fill_dmabuf_desc(in_desc, input[k], dup(input[k].fd), (uint64_t)(k + 1));
			XrWeaveOverlayDmabufDescDXR ov_desc = {(XrStructureType)XR_TYPE_WEAVE_OVERLAY_DMABUF_DESC_DXR};
			weave_fill_overlay_desc(ov_desc, ovimg, dup(ovimg.fd), 0);
			XrWeaveSubmitSyncDXR sync = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_SYNC_DXR};
			sync.acquireFenceFd = acq_fd;
			XrWeaveSubmitOverlayUnchangedDXR unch = {
			    (XrStructureType)XR_TYPE_WEAVE_SUBMIT_OVERLAY_UNCHANGED_DXR};
			unch.overlayUnchanged = XR_TRUE;
			XrWeaveSubmitOverlaysDXR ov = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_OVERLAYS_DXR};
			XrWeaveSubmitRectsDXR batch = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_RECTS_DXR};
			batch.rectCount = 2;
			batch.rects = rects;
			ov_desc.next = &sync;
			in_desc.next = &ov_desc;
			unch.next = &in_desc;
			ov.next = &unch;
			batch.next = &ov;
			XrWeaveSubmitInfoDXR submit = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
			submit.next = &batch;
			submit.firstChunk = XR_TRUE;
			XrWeaveOutputSyncDXR out_sync = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_SYNC_DXR};
			XrWeaveOutputDmabufDXR out_dmabuf = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DMABUF_DXR};
			out_dmabuf.next = &out_sync;
			XrWeaveOutputDXR out = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DXR};
			out.next = &out_dmabuf;
			const XrResult r = pfn_submit(session, &submit, &out);
			if (XR_FAILED(r)) {
				close(in_desc.fd);
				close(ov_desc.fd);
				close(acq_fd);
				LOG("FAIL: stale overlay: step %d (%s overlay %ux%u) REFUSED (%d) — a size mismatch must "
				    "not refuse the submit",
				    step, use_stale ? "stale" : "matching", ovimg.w, ovimg.h, (int)r);
				sok = false;
				break;
			}
			if (out_dmabuf.fd >= 0) {
				close(out_dmabuf.fd); // same window size: not expected, harmless
			}
			if (!dmabuf_readback(c, output, rb, out_sync.releaseFenceFd)) {
				sok = false;
				break;
			}
			std::vector<uint8_t> px((const uint8_t *)rb.map, (const uint8_t *)rb.map + rb.size);
			char what[96];
			snprintf(what, sizeof(what), "dma-buf step %d, %s overlay %ux%u", step,
			         use_stale ? "STALE" : "matching", ovimg.w, ovimg.h);
			sok = stale_check(px, kWinW, k == 0, !use_stale, what);
			if (step == 0) {
				dump_ppm(px, kWinW, kWinH, dump_dir + "/weave_probe_linux_dmabuf_stale_overlay.ppm");
			}
		}
		LOG("stale overlay (dma-buf): %s", sok ? "PASS" : "FAIL");
		pass = pass && sok;
		vkDeviceWaitIdle(vk.device);
		if (stale.image != VK_NULL_HANDLE) {
			weave_destroy_dmabuf_image(vk.device, stale);
		}
		if (stale_staging.buffer != VK_NULL_HANDLE) {
			destroy_buffer(vk, stale_staging);
		}
	}

	weave_destroy_dmabuf_image(vk.device, output);

	// ---- v6 N-view atlas over dma-buf (2x1 red|cyan, zero-copy) -> WHITE.
	{
		const uint32_t cvw = 640, cvh = 360;
		DmabufImage nv;
		Buffer nv_staging;
		bool v6ok = weave_create_dmabuf_image(c.dev, 2 * cvw, cvh, VK_FORMAT_B8G8R8A8_UNORM,
		                                      kWeaveFourccARGB8888, force_linear, nv) &&
		            create_buffer(vk, (VkDeviceSize)2 * cvw * cvh * 4, nv_staging);
		if (v6ok) {
			std::vector<uint8_t> nv_px((size_t)2 * cvw * cvh * 4);
			for (uint32_t y = 0; y < cvh; y++) {
				for (uint32_t x = 0; x < cvw; x++) {
					put_px(nv_px, 2 * cvw, (int)x, (int)y, 0xFF, 0x00, 0x00);
					put_px(nv_px, 2 * cvw, (int)(cvw + x), (int)y, 0x00, 0xFF, 0xFF);
				}
			}
			memcpy(nv_staging.map, nv_px.data(), nv_px.size());
		}
		DmabufImage v6out;
		int rel = -1;
		for (int frame = 0; v6ok && frame < 3; frame++) {
			int acq_fd = -1;
			if (!dmabuf_upload(c, nv, nv_staging, true, &acq_fd)) {
				v6ok = false;
				break;
			}
			XrWeaveSubmitSyncDXR sync = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_SYNC_DXR};
			sync.acquireFenceFd = acq_fd;
			XrWeaveDmabufDescDXR d = {(XrStructureType)XR_TYPE_WEAVE_DMABUF_DESC_DXR};
			weave_fill_dmabuf_desc(d, nv, dup(nv.fd), 7);
			d.next = &sync;
			XrWeaveSubmitLayoutDXR lay = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_LAYOUT_DXR};
			lay.next = &d;
			lay.viewCount = 2;
			lay.tileColumns = 2;
			lay.tileRows = 1;
			lay.contentViewWidth = cvw;
			lay.contentViewHeight = cvh;
			XrWeaveSubmitInfoDXR s = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
			s.next = &lay;
			s.firstChunk = XR_TRUE;
			XrWeaveOutputSyncDXR os = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_SYNC_DXR};
			XrWeaveOutputDmabufDXR od = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DMABUF_DXR};
			od.next = &os;
			XrWeaveOutputDXR o = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DXR};
			o.next = &od;
			XrResult r = pfn_submit(session, &s, &o);
			if (XR_FAILED(r)) {
				close(d.fd);
				close(acq_fd);
				LOG("v6 FAIL: xrWeaveSubmitDXR (dma-buf) frame %d -> %d", frame, (int)r);
				v6ok = false;
				break;
			}
			if (od.fd >= 0) {
				if (v6out.image == VK_NULL_HANDLE && weave_import_dmabuf_output(c.dev, od, v6out)) {
					LOG("v6: woven output %ux%u modifier 0x%016llx", od.width, od.height,
					    (unsigned long long)od.drmModifier);
				} else {
					close(od.fd);
				}
			}
			if (rel >= 0) {
				close(rel);
			}
			rel = os.releaseFenceFd; // wait only the last frame's
		}
		if (v6ok && v6out.image != VK_NULL_HANDLE && v6out.w == cvw && v6out.h == cvh) {
			Buffer v6rb;
			v6ok = create_buffer(vk, (VkDeviceSize)cvw * cvh * 4, v6rb) && dmabuf_readback(c, v6out, v6rb, rel);
			rel = -1;
			if (v6ok) {
				std::vector<uint8_t> v6px((const uint8_t *)v6rb.map, (const uint8_t *)v6rb.map + v6rb.size);
				dump_ppm(v6px, cvw, cvh, dump_dir + "/weave_probe_linux_dmabuf_v6_output.ppm");
				uint8_t r, g, b, a;
				sample(v6px, cvw, (int)cvw / 2, (int)cvh / 2, &r, &g, &b, &a);
				v6ok = r > 150 && g > 150 && b > 150;
				LOG("v6 centre @(%u,%u) = (%u,%u,%u) want white -> %s", cvw / 2, cvh / 2, r, g, b,
				    v6ok ? "OK" : "WRONG");
				destroy_buffer(vk, v6rb);
			}
		} else if (v6ok) {
			LOG("v6 FAIL: no %ux%u woven dma-buf", cvw, cvh);
			v6ok = false;
		}
		if (rel >= 0) {
			close(rel);
		}
		LOG("v6 N-view atlas (dma-buf): %s", v6ok ? "PASS" : "FAIL");
		pass = pass && v6ok;
		if (v6out.image != VK_NULL_HANDLE) {
			weave_destroy_dmabuf_image(vk.device, v6out);
		}
		vkDeviceWaitIdle(vk.device);
		weave_destroy_dmabuf_image(vk.device, nv);
		destroy_buffer(vk, nv_staging);
	}

	vkDeviceWaitIdle(vk.device);
	for (int i = 0; i < 2; i++) {
		weave_destroy_dmabuf_image(vk.device, input[i]);
		destroy_buffer(vk, staging[i]);
	}
	weave_destroy_dmabuf_image(vk.device, overlay);
	destroy_buffer(vk, ov_staging);
	destroy_buffer(vk, rb);
	vkDestroySemaphore(vk.device, c.acq_sem, nullptr);
	vkDestroySemaphore(vk.device, c.rel_sem, nullptr);
	vkDestroyFence(vk.device, c.up_fence, nullptr);
	vkDestroyFence(vk.device, c.rb_fence, nullptr);
	return pass;
}


/*
 *
 * --span2d: off-panel flat 2D (#1654 on the service path).
 *
 */

struct PanelRect
{
	int32_t left = 0, top = 0;
	uint32_t w = 0, h = 0;
};

//! One pixel check: @p want is the expected RGB (each channel within 60) with alpha > 200.
static bool
span_check(const std::vector<uint8_t> &px,
           uint32_t w,
           const char *what,
           int x,
           int y,
           uint8_t wr,
           uint8_t wg,
           uint8_t wb)
{
	uint8_t r, g, b, a;
	sample(px, w, x, y, &r, &g, &b, &a);
	auto near = [](uint8_t v, uint8_t want) { return (v > want ? v - want : want - v) <= 60; };
	const bool ok = near(r, wr) && near(g, wg) && near(b, wb) && a > 200;
	LOG("  %-34s @(%4d,%3d) = (%3u,%3u,%3u,a=%3u) want (%3u,%3u,%3u) -> %s", what, x, y, r, g, b, a, wr, wg, wb,
	    ok ? "OK" : "WRONG");
	return ok;
}

static bool
span_bind(XrSession session, PFN_xrWeaveBindWindow2DXR pfn_bind2, int32_t x, int32_t y, uint32_t w, uint32_t h)
{
	XrWeaveWindowGeometryDXR geom = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_GEOMETRY_DXR};
	geom.windowOriginOnScreen = {x, y};
	geom.clientSize = {(int32_t)w, (int32_t)h};
	geom.displayId = -1;
	XrWeaveBindWindowInfoDXR bind = {(XrStructureType)XR_TYPE_WEAVE_BIND_WINDOW_INFO_DXR};
	bind.next = &geom;
	bind.windowHandle = (void *)(uintptr_t)0x1;
	XrResult r = pfn_bind2(session, &bind);
	if (XR_FAILED(r)) {
		LOG("FAIL: re-bind geometry (%d,%d) -> %d", x, y, (int)r);
		return false;
	}
	return true;
}

/*!
 * Submit @p submit a few times and read the output back. The output fd is
 * handed out once per allocation; @p out_img keeps the import across calls and
 * is replaced when the service hands a new one (a v6 resize).
 */
static bool
span_submit_readback(Vk &vk,
                     XrSession session,
                     PFN_xrWeaveSubmitDXR pfn_submit,
                     const XrWeaveSubmitInfoDXR &submit,
                     Image &out_img,
                     std::vector<uint8_t> &px)
{
	for (int frame = 0; frame < 3; frame++) {
		XrWeaveOutputDXR out = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DXR};
		XrResult r = pfn_submit(session, &submit, &out);
		if (XR_FAILED(r)) {
			LOG("FAIL: xrWeaveSubmitDXR -> %d", (int)r);
			return false;
		}
		if (out.weavedTexture != nullptr) {
			if (out_img.image != VK_NULL_HANDLE) {
				destroy_image(vk, out_img);
			}
			if (!import_output_image(vk, (int)(intptr_t)out.weavedTexture, out.width, out.height, out_img)) {
				LOG("FAIL: import of the woven output");
				return false;
			}
		}
	}
	if (out_img.image == VK_NULL_HANDLE) {
		LOG("FAIL: no woven output was handed back");
		return false;
	}
	return readback(vk, out_img, px);
}

static bool
run_span2d(Vk &vk,
           XrSession session,
           PFN_xrWeaveBindWindow2DXR pfn_bind2,
           PFN_xrWeaveSubmitDXR pfn_submit,
           const PanelRect &panel,
           const std::string &dump_dir)
{
	LOG("span2d: panel at (%d,%d) %ux%u; window %ux%u", panel.left, panel.top, panel.w, panel.h, kWinW, kWinH);

	// Batch input. Rect A's left eye is split WHITE | BLACK so the flat 2D
	// must land in register: the unsqueezed left eye is white over the rect's
	// left half and black over its right half. Its right eye is black, so the
	// on-panel anaglyph weave is RED | BLACK. Rect B: left BLACK, right WHITE
	// -> flat BLACK, woven CYAN.
	std::vector<uint8_t> in_px((size_t)kWinW * kWinH * 4);
	for (uint32_t y = 0; y < kWinH; y++) {
		for (uint32_t x = 0; x < kWinW; x++) {
			put_px(in_px, kWinW, (int)x, (int)y, 32, 32, 32);
		}
	}
	fill_sbs_rect(in_px, kWinW, kRectA, 0x00, 0x00);
	for (int y = kRectA.offset.y; y < kRectA.offset.y + kRectA.extent.height; y++) {
		for (int x = kRectA.offset.x; x < kRectA.offset.x + kRectA.extent.width / 4; x++) {
			put_px(in_px, kWinW, x, y, 0xFF, 0xFF, 0xFF);
		}
	}
	fill_sbs_rect(in_px, kWinW, kRectB, 0x00, 0xFF);
	std::vector<uint8_t> ov_px((size_t)kWinW * kWinH * 4, 0);
	for (int y = kOverlayBar.offset.y; y < kOverlayBar.offset.y + kOverlayBar.extent.height; y++) {
		for (int x = kOverlayBar.offset.x; x < kOverlayBar.offset.x + kOverlayBar.extent.width; x++) {
			put_px(ov_px, kWinW, x, y, 230, 13, 230, 255);
		}
	}
	Image input, overlay, out_img;
	if (!create_exported_image(vk, kWinW, kWinH, input) || !upload_and_release(vk, input, in_px) ||
	    !create_exported_image(vk, kWinW, kWinH, overlay) || !upload_and_release(vk, overlay, ov_px)) {
		LOG("FAIL: span2d image setup");
		return false;
	}

	XrRect2Di rects[2] = {kRectA, kRectB};
	XrWeaveSubmitOverlaysDXR ov = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_OVERLAYS_DXR};
	ov.overlayTexture = (void *)(intptr_t)overlay.fd;
	XrWeaveSubmitRectsDXR batch = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_RECTS_DXR};
	batch.next = &ov;
	batch.rectCount = 2;
	batch.rects = rects;
	XrWeaveSubmitInfoDXR submit = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
	submit.next = &batch;
	submit.firstChunk = XR_TRUE;
	submit.inputTexture = (void *)(intptr_t)input.fd;

	const uint8_t W = 255, K = 0;
	// Sample points (window px). A's flat left half / right half, B's centre,
	// the overlay bar on both sides of x = 640.
	const int ax_l = kRectA.offset.x + kRectA.extent.width / 4;     // 180: flat WHITE, woven RED
	const int ax_r = kRectA.offset.x + 3 * kRectA.extent.width / 4; // 340: BLACK either way
	const int ay = kRectA.offset.y + kRectA.extent.height / 2;
	const int bx = kRectB.offset.x + kRectB.extent.width / 2;
	const int by = kRectB.offset.y + kRectB.extent.height / 2;
	const int bar_y = kOverlayBar.offset.y + kOverlayBar.extent.height / 2;

	bool pass = true;
	std::vector<uint8_t> px;
	struct Case
	{
		const char *name;
		int32_t x, y; // window origin, desktop-absolute
	} cases[] = {
	    // Left 640 columns off the panel (to its left): rect A flat, B woven.
	    {"straddle-left", panel.left - 640, panel.top + 48},
	    // Rows >= 300 off the panel (below it): rect B flat, A woven.
	    {"straddle-bottom", panel.left + 64, panel.top + (int32_t)panel.h - 300},
	    // Entirely off (left of the panel): everything flat, weave skipped.
	    {"off-panel", panel.left - (int32_t)kWinW - 100, panel.top + 48},
	    // Back on: the plain weave again.
	    {"on-panel", panel.left + 64, panel.top + 48},
	};
	for (const Case &c : cases) {
		LOG("span2d case %s: window at (%d,%d)", c.name, c.x, c.y);
		if (!span_bind(session, pfn_bind2, c.x, c.y, kWinW, kWinH) ||
		    !span_submit_readback(vk, session, pfn_submit, submit, out_img, px)) {
			pass = false;
			break;
		}
		if (out_img.w != kWinW || out_img.h != kWinH) {
			LOG("FAIL: output %ux%u != window", out_img.w, out_img.h);
			pass = false;
			break;
		}
		dump_ppm(px, out_img.w, out_img.h, dump_dir + "/weave_probe_linux_span2d_" + c.name + ".ppm");
		const bool a_off = strcmp(c.name, "straddle-left") == 0 || strcmp(c.name, "off-panel") == 0;
		const bool b_off = strcmp(c.name, "straddle-bottom") == 0 || strcmp(c.name, "off-panel") == 0;
		bool ok = true;
		if (a_off) {
			ok &= span_check(px, kWinW, "rectA left half (flat WHITE)", ax_l, ay, W, W, W);
		} else {
			ok &= span_check(px, kWinW, "rectA left half (woven RED)", ax_l, ay, W, K, K);
		}
		ok &= span_check(px, kWinW, "rectA right half (BLACK)", ax_r, ay, K, K, K);
		if (b_off) {
			ok &= span_check(px, kWinW, "rectB (flat BLACK)", bx, by, K, K, K);
		} else {
			ok &= span_check(px, kWinW, "rectB (woven CYAN)", bx, by, K, W, W);
		}
		ok &= span_check(px, kWinW, "overlay bar x=300 (MAGENTA)", 300, bar_y, 230, 13, 230);
		ok &= span_check(px, kWinW, "overlay bar x=900 (MAGENTA)", 900, bar_y, 230, 13, 230);
		{
			uint8_t r, g, b, a;
			sample(px, kWinW, 10, 10, &r, &g, &b, &a);
			const bool gap = a < 40;
			LOG("  %-34s @(%4d,%3d) alpha=%u want ~0 -> %s", "gap outside every rect", 10, 10, a,
			    gap ? "OK" : "WRONG");
			ok &= gap;
		}
		LOG("span2d case %s: %s", c.name, ok ? "PASS" : "FAIL");
		pass = pass && ok;
	}
	destroy_image(vk, out_img);

	// v6 N-view atlas (2x1 red|cyan, content view 640x360 = the 1280x720
	// window at viewScale 0.5), window straddling the panel's left edge: the
	// output's left half (window x < 640 -> output x < 320) is flat = the
	// centre tile (view 0, RED); the right half is woven (anaglyph WHITE).
	if (pass) {
		const uint32_t cvw = 640, cvh = 360;
		std::vector<uint8_t> nv_px((size_t)2 * cvw * cvh * 4);
		for (uint32_t y = 0; y < cvh; y++) {
			for (uint32_t x = 0; x < cvw; x++) {
				put_px(nv_px, 2 * cvw, (int)x, (int)y, 0xFF, 0x00, 0x00);
				put_px(nv_px, 2 * cvw, (int)(cvw + x), (int)y, 0x00, 0xFF, 0xFF);
			}
		}
		Image nv_input;
		bool ok = create_exported_image(vk, 2 * cvw, cvh, nv_input) && upload_and_release(vk, nv_input, nv_px);
		XrWeaveSubmitLayoutDXR lay = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_LAYOUT_DXR};
		lay.viewCount = 2;
		lay.tileColumns = 2;
		lay.tileRows = 1;
		lay.contentViewWidth = cvw;
		lay.contentViewHeight = cvh;
		XrWeaveSubmitInfoDXR v6 = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
		v6.next = &lay;
		v6.inputTexture = (void *)(intptr_t)nv_input.fd;
		v6.firstChunk = XR_TRUE;
		LOG("span2d case v6-straddle-left: window at (%d,%d)", panel.left - 640, panel.top + 48);
		ok = ok && span_bind(session, pfn_bind2, panel.left - 640, panel.top + 48, kWinW, kWinH) &&
		     span_submit_readback(vk, session, pfn_submit, v6, out_img, px);
		if (ok && (out_img.w != cvw || out_img.h != cvh)) {
			LOG("FAIL: v6 output %ux%u != %ux%u", out_img.w, out_img.h, cvw, cvh);
			ok = false;
		}
		if (ok) {
			dump_ppm(px, cvw, cvh, dump_dir + "/weave_probe_linux_span2d_v6.ppm");
			ok &= span_check(px, cvw, "v6 off-panel half (flat RED)", 160, 180, W, K, K);
			ok &= span_check(px, cvw, "v6 seam, off side (flat RED)", 318, 180, W, K, K);
			ok &= span_check(px, cvw, "v6 seam, on side (woven WHITE)", 322, 180, W, W, W);
			ok &= span_check(px, cvw, "v6 on-panel half (woven WHITE)", 480, 180, W, W, W);
		}
		LOG("span2d case v6-straddle-left: %s", ok ? "PASS" : "FAIL");
		pass = pass && ok;
		destroy_image(vk, out_img);
		destroy_image(vk, nv_input);
	}

	destroy_image(vk, input);
	destroy_image(vk, overlay);
	return pass;
}

/*
 *
 * --flat-regions: flat regions painted flat (spec v8 on desktop Linux).
 *
 */

//! Output pixel == input pixel (each channel within 3, both opaque).
static bool
flat_check_equal(const std::vector<uint8_t> &out_px,
                 const std::vector<uint8_t> &in_px,
                 uint32_t w,
                 const char *what,
                 int x,
                 int y)
{
	uint8_t r, g, b, a, ir, ig, ib, ia;
	sample(out_px, w, x, y, &r, &g, &b, &a);
	sample(in_px, w, x, y, &ir, &ig, &ib, &ia);
	auto near = [](uint8_t v, uint8_t want) { return (v > want ? v - want : want - v) <= 3; };
	const bool ok = near(r, ir) && near(g, ig) && near(b, ib) && a > 200;
	LOG("  %-34s @(%4d,%3d) = (%3u,%3u,%3u,a=%3u) want input (%3u,%3u,%3u) -> %s", what, x, y, r, g, b, a, ir, ig,
	    ib, ok ? "OK" : "WRONG");
	return ok;
}

static bool
flat_check_gap(const std::vector<uint8_t> &px, uint32_t w, const char *what, int x, int y)
{
	uint8_t r, g, b, a;
	sample(px, w, x, y, &r, &g, &b, &a);
	const bool ok = a < 40;
	LOG("  %-34s @(%4d,%3d) alpha=%u want ~0 (woven gap) -> %s", what, x, y, a, ok ? "OK" : "WRONG");
	return ok;
}

static bool
run_flat_regions(Vk &vk,
                 XrSession session,
                 PFN_xrWeaveBindWindow2DXR pfn_bind2,
                 PFN_xrWeaveSubmitDXR pfn_submit,
                 PFN_xrWeaveSetScreenFlatRegionsDXR pfn_set_flat,
                 const PanelRect &panel,
                 const std::string &dump_dir)
{
	// On the panel, so nothing is off-panel flat (#1654) and every flat pixel
	// below is the flat-region paint's.
	const int32_t ox = panel.left + 64, oy = panel.top + 48;
	LOG("flat: window at (%d,%d) %ux%u on a %ux%u panel", ox, oy, kWinW, kWinH, panel.w, panel.h);
	if (!span_bind(session, pfn_bind2, ox, oy, kWinW, kWinH)) {
		return false;
	}

	// Page: grey background; rect A (left WHITE | right BLACK -> woven RED),
	// rect B (left BLACK | right WHITE -> woven CYAN). A GREEN "popup" is drawn
	// INTO the page over rect A's right (SBS right-eye) half — woven it would be
	// split into an eye and interlaced, flat it must read GREEN 1:1.
	const XrRect2Di popup = {{300, 150}, {80, 60}};
	std::vector<uint8_t> in_px((size_t)kWinW * kWinH * 4);
	for (uint32_t y = 0; y < kWinH; y++) {
		for (uint32_t x = 0; x < kWinW; x++) {
			put_px(in_px, kWinW, (int)x, (int)y, 32, 32, 32);
		}
	}
	fill_sbs_rect(in_px, kWinW, kRectA, 0xFF, 0x00);
	fill_sbs_rect(in_px, kWinW, kRectB, 0x00, 0xFF);
	for (int y = popup.offset.y; y < popup.offset.y + popup.extent.height; y++) {
		for (int x = popup.offset.x; x < popup.offset.x + popup.extent.width; x++) {
			put_px(in_px, kWinW, x, y, 0x00, 0xC8, 0x00);
		}
	}
	std::vector<uint8_t> ov_px((size_t)kWinW * kWinH * 4, 0);
	for (int y = kOverlayBar.offset.y; y < kOverlayBar.offset.y + kOverlayBar.extent.height; y++) {
		for (int x = kOverlayBar.offset.x; x < kOverlayBar.offset.x + kOverlayBar.extent.width; x++) {
			put_px(ov_px, kWinW, x, y, 230, 13, 230, 255);
		}
	}
	Image input, overlay, out_img;
	if (!create_exported_image(vk, kWinW, kWinH, input) || !upload_and_release(vk, input, in_px) ||
	    !create_exported_image(vk, kWinW, kWinH, overlay) || !upload_and_release(vk, overlay, ov_px)) {
		LOG("FAIL: flat image setup");
		return false;
	}

	XrRect2Di rects[2] = {kRectA, kRectB};
	XrWeaveSubmitOverlaysDXR ov = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_OVERLAYS_DXR};
	ov.overlayTexture = (void *)(intptr_t)overlay.fd;
	XrWeaveSubmitRectsDXR batch = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_RECTS_DXR};
	batch.next = &ov;
	batch.rectCount = 2;
	batch.rects = rects;
	XrWeaveSubmitFlatRegionsDXR flat = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_FLAT_REGIONS_DXR};
	flat.rectCount = 1;
	flat.rects = &popup;
	XrWeaveSubmitInfoDXR submit = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
	submit.firstChunk = XR_TRUE;
	submit.inputTexture = (void *)(intptr_t)input.fd;

	// Sticky latch (screen-absolute): rect B's left quarter, and a 100x100 rect
	// centred on the window's top-left corner (clipped to its 50x50 inside).
	const XrRect2Di sticky[2] = {
	    {{ox + kRectB.offset.x, oy + kRectB.offset.y}, {100, kRectB.extent.height}},
	    {{ox - 50, oy - 50}, {100, 100}},
	};

	const int pop_x = popup.offset.x + popup.extent.width / 2, pop_y = popup.offset.y + popup.extent.height / 2;
	const int a_x = kRectA.offset.x + 40, a_y = kRectA.offset.y + kRectA.extent.height / 2;
	const int bl_x = kRectB.offset.x + 50, b_y = kRectB.offset.y + kRectB.extent.height / 2;
	const int br_x = kRectB.offset.x + 300;
	const int bar_y = kOverlayBar.offset.y + kOverlayBar.extent.height / 2;
	const uint8_t W = 255, K = 0;

	struct Case
	{
		const char *name;
		bool per_submit;
		int sticky; // -1 = leave the latch, 0 = clear, 2 = latch both rects
	} cases[] = {
	    {"baseline", false, -1},
	    {"per-submit", true, -1},
	    {"sticky", false, 2},
	    {"composed", true, -1},
	    {"cleared", false, 0},
	};
	bool pass = true;
	std::vector<uint8_t> px;
	for (const Case &c : cases) {
		LOG("flat case %s", c.name);
		if (c.sticky >= 0) {
			XrResult r = pfn_set_flat(session, (uint32_t)c.sticky, c.sticky > 0 ? sticky : nullptr);
			if (XR_FAILED(r)) {
				LOG("FAIL: xrWeaveSetScreenFlatRegionsDXR(%d) -> %d", c.sticky, (int)r);
				pass = false;
				break;
			}
		}
		batch.next = &ov;
		ov.next = c.per_submit ? &flat : nullptr;
		submit.next = &batch;
		if (!span_submit_readback(vk, session, pfn_submit, submit, out_img, px)) {
			pass = false;
			break;
		}
		if (out_img.w != kWinW || out_img.h != kWinH) {
			LOG("FAIL: output %ux%u != window", out_img.w, out_img.h);
			pass = false;
			break;
		}
		dump_ppm(px, out_img.w, out_img.h, dump_dir + "/weave_probe_linux_flat_" + c.name + ".ppm");
		const bool popup_flat = c.per_submit;
		const bool sticky_flat = strcmp(c.name, "sticky") == 0 || strcmp(c.name, "composed") == 0;
		bool ok = true;
		if (popup_flat) {
			ok &= flat_check_equal(px, in_px, kWinW, "popup (flat = page GREEN)", pop_x, pop_y);
			ok &= flat_check_equal(px, in_px, kWinW, "popup corner (flat)", popup.offset.x + 2,
			                       popup.offset.y + 2);
		} else {
			// Woven: the left eye there is rect A's white half -> R = 255,
			// never the popup's R = 0.
			uint8_t r, g, b, a;
			sample(px, kWinW, pop_x, pop_y, &r, &g, &b, &a);
			const bool woven = r > 200;
			LOG("  %-34s @(%4d,%3d) = (%3u,%3u,%3u,a=%3u) want R>200 (woven) -> %s", "popup (woven)", pop_x,
			    pop_y, r, g, b, a, woven ? "OK" : "WRONG");
			ok &= woven;
		}
		ok &= span_check(px, kWinW, "rectA outside popup (woven RED)", a_x, a_y, W, K, K);
		if (sticky_flat) {
			ok &= flat_check_equal(px, in_px, kWinW, "rectB left quarter (flat = page)", bl_x, b_y);
			ok &= flat_check_equal(px, in_px, kWinW, "clipped sticky corner (flat = grey)", 25, 25);
		} else {
			ok &= span_check(px, kWinW, "rectB left quarter (woven CYAN)", bl_x, b_y, K, W, W);
			ok &= flat_check_gap(px, kWinW, "window corner", 25, 25);
		}
		ok &= span_check(px, kWinW, "rectB right part (woven CYAN)", br_x, b_y, K, W, W);
		ok &= flat_check_gap(px, kWinW, "gap outside every rect", 640, 300);
		ok &= span_check(px, kWinW, "overlay bar (MAGENTA)", 300, bar_y, 230, 13, 230);
		LOG("flat case %s: %s", c.name, ok ? "PASS" : "FAIL");
		pass = pass && ok;
	}
	destroy_image(vk, out_img);

	// v6 N-view (2x1 red|cyan at 640x360 = the window at viewScale 0.5): the
	// window's right half flagged flat comes back as the centre view (RED) at
	// output x >= 320, the left half woven (anaglyph WHITE).
	if (pass) {
		const uint32_t cvw = 640, cvh = 360;
		std::vector<uint8_t> nv_px((size_t)2 * cvw * cvh * 4);
		for (uint32_t y = 0; y < cvh; y++) {
			for (uint32_t x = 0; x < cvw; x++) {
				put_px(nv_px, 2 * cvw, (int)x, (int)y, 0xFF, 0x00, 0x00);
				put_px(nv_px, 2 * cvw, (int)(cvw + x), (int)y, 0x00, 0xFF, 0xFF);
			}
		}
		Image nv_input;
		bool ok = create_exported_image(vk, 2 * cvw, cvh, nv_input) && upload_and_release(vk, nv_input, nv_px);
		XrWeaveSubmitLayoutDXR lay = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_LAYOUT_DXR};
		const XrRect2Di right_half = {{(int32_t)kWinW / 2, 0}, {(int32_t)kWinW / 2, (int32_t)kWinH}};
		XrWeaveSubmitFlatRegionsDXR v6_flat = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_FLAT_REGIONS_DXR};
		v6_flat.rectCount = 1;
		v6_flat.rects = &right_half;
		lay.next = &v6_flat;
		lay.viewCount = 2;
		lay.tileColumns = 2;
		lay.tileRows = 1;
		lay.contentViewWidth = cvw;
		lay.contentViewHeight = cvh;
		XrWeaveSubmitInfoDXR v6 = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
		v6.next = &lay;
		v6.inputTexture = (void *)(intptr_t)nv_input.fd;
		v6.firstChunk = XR_TRUE;
		LOG("flat case v6-right-half");
		ok = ok && span_submit_readback(vk, session, pfn_submit, v6, out_img, px);
		if (ok && (out_img.w != cvw || out_img.h != cvh)) {
			LOG("FAIL: v6 output %ux%u != %ux%u", out_img.w, out_img.h, cvw, cvh);
			ok = false;
		}
		if (ok) {
			dump_ppm(px, cvw, cvh, dump_dir + "/weave_probe_linux_flat_v6.ppm");
			ok &= span_check(px, cvw, "v6 left half (woven WHITE)", 160, 180, W, W, W);
			ok &= span_check(px, cvw, "v6 seam, woven side", 318, 180, W, W, W);
			ok &= span_check(px, cvw, "v6 seam, flat side (RED)", 322, 180, W, K, K);
			ok &= span_check(px, cvw, "v6 right half (flat RED)", 480, 180, W, K, K);
		}
		LOG("flat case v6-right-half: %s", ok ? "PASS" : "FAIL");
		pass = pass && ok;
		destroy_image(vk, out_img);
		destroy_image(vk, nv_input);
	}

	destroy_image(vk, input);
	destroy_image(vk, overlay);
	return pass;
}

/*
 *
 * --lift (XR_DXR_lift §6, ADR-053 P5 step C): rect A holds 2D and is lifted on
 * a spec-3 SBS stream. The twin of the macOS probe's --lift leg.
 *
 */

//! Current size of the service log (where this run's lines start); 0 if unreadable.
static long
lift_log_mark(const char *path)
{
	FILE *f = fopen(path, "r");
	if (f == nullptr) {
		return 0;
	}
	fseek(f, 0, SEEK_END);
	const long end = ftell(f);
	fclose(f);
	return end > 0 ? end : 0;
}

//! --service-log: the service's "lift rect: stream" lines since @p from (snapshot + woven required).
static bool
lift_log_check(const char *path, long from)
{
	FILE *f = fopen(path, "r");
	if (f == nullptr) {
		LOG("lift log: cannot open %s", path);
		return false;
	}
	fseek(f, from, SEEK_SET);
	int snapshots = 0, woven = 0, failed = 0;
	char line[1024];
	while (fgets(line, sizeof(line), f) != nullptr) {
		if (strstr(line, "lift rect: stream") == nullptr) {
			continue;
		}
		line[strcspn(line, "\n")] = '\0';
		LOG("lift log: %s", line);
		snapshots += strstr(line, " snapshot ") != nullptr ? 1 : 0;
		woven += strstr(line, " woven ") != nullptr ? 1 : 0;
		failed += strstr(line, " failed: ") != nullptr ? 1 : 0;
	}
	fclose(f);
	const bool ok = snapshots > 0 && woven > 0;
	LOG("lift log: %d snapshot / %d woven / %d failed line(s) (want snapshot + woven; the service needs "
	    "XRT_LOG=info) -> %s",
	    snapshots, woven, failed, ok ? "OK" : "WRONG");
	return ok;
}

static bool
run_lift(Vk &vk,
         XrInstance instance,
         XrSession session,
         PFN_xrWeaveBindWindow2DXR pfn_bind2,
         PFN_xrWeaveSubmitDXR pfn_submit,
         const PanelRect &panel,
         Image &fallback_out,
         const char *service_log,
         const std::string &dump_dir)
{
	bool lift_ok = true;
	const long log_from = service_log != nullptr ? lift_log_mark(service_log) : 0;

	// Put rect A's centre on the panel's centre. A lifted rect's TRACKED
	// viewpoints are the eyes rebased to the rect centre, so the views' shift
	// grows with the viewer's offset from the rect: at the stage-A origin
	// (64,48) rect A sits ~0.12 m left of a laptop panel's centre, and the sim
	// provider's synthetic parallax (0.1 x offset / rect width) pushes both
	// views past the red half — rect A reads blue, a correct lift of an
	// off-axis rect. The macOS probe binds no geometry, so its rect is fitted
	// to the panel centre; this is the same on-axis geometry.
	const int32_t ax = kRectA.offset.x + kRectA.extent.width / 2;
	const int32_t ay = kRectA.offset.y + kRectA.extent.height / 2;
	const int32_t lox = panel.left + (int32_t)panel.w / 2 - ax;
	const int32_t loy = panel.top + (int32_t)panel.h / 2 - ay;
	if (!span_bind(session, pfn_bind2, lox, loy, kWinW, kWinH)) {
		LOG("lift FAIL: re-bind with rect A on the panel axis");
		return false;
	}
	LOG("lift: window re-bound at (%d,%d): rect A centred on the panel (%d,%d %ux%u)", lox, loy, panel.left,
	    panel.top, panel.w, panel.h);
	PFN_xrGetLiftPropertiesDXR pfn_props = nullptr;
	PFN_xrCreateLiftStreamDXR pfn_create = nullptr;
	PFN_xrDestroyLiftStreamDXR pfn_destroy = nullptr;
	xrGetInstanceProcAddr(instance, "xrGetLiftPropertiesDXR", (PFN_xrVoidFunction *)&pfn_props);
	xrGetInstanceProcAddr(instance, "xrCreateLiftStreamDXR", (PFN_xrVoidFunction *)&pfn_create);
	xrGetInstanceProcAddr(instance, "xrDestroyLiftStreamDXR", (PFN_xrVoidFunction *)&pfn_destroy);
	XrLiftPropertiesDXR props = {XR_TYPE_LIFT_PROPERTIES_DXR};
	XrLiftStreamDXR stream = XR_NULL_HANDLE;
	if (pfn_props == nullptr || pfn_create == nullptr || pfn_destroy == nullptr) {
		LOG("lift FAIL: XR_DXR_lift entry points missing");
		lift_ok = false;
	} else {
		// Readiness: SBS appears once the service's provider is up (it may be ACTIVATING first).
		for (int i = 0; i < 100; i++) {
			if (XR_SUCCEEDED(pfn_props(session, &props)) &&
			    (props.supportedModes & XR_LIFT_MODE_SBS_BIT_DXR) != 0 &&
			    props.state == XR_LIFT_STATE_READY_DXR) {
				break;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		LOG("lift properties: modes=0x%llx state=%d maxViews=%u backend='%s'",
		    (unsigned long long)props.supportedModes, (int)props.state, props.maxViews, props.backend);
		XrLiftStreamCreateInfoDXR ci = {XR_TYPE_LIFT_STREAM_CREATE_INFO_DXR};
		ci.mode = XR_LIFT_MODE_SBS_DXR;
		ci.inputScale = 1.0f;
		XrResult cr = pfn_create(session, &ci, &stream);
		if (XR_FAILED(cr)) {
			LOG("lift FAIL: xrCreateLiftStreamDXR(SBS) -> %d (service needs a provider: "
			    "DXR_CONV_SIM_CONVERSION_ENABLE=1)",
			    (int)cr);
			lift_ok = false;
		}
	}

	// The input: the stage-A page (rect B still squeezed-SBS black|white) with
	// rect A replaced by a 2D frame, left half red, right half blue. A fresh
	// OPAQUE_FD image (the macOS probe rewrites its shared IOSurface in place).
	Image lin;
	if (lift_ok) {
		std::vector<uint8_t> px((size_t)kWinW * kWinH * 4);
		for (uint32_t y = 0; y < kWinH; y++) {
			for (uint32_t x = 0; x < kWinW; x++) {
				put_px(px, kWinW, (int)x, (int)y, 32, 32, 32);
			}
		}
		fill_sbs_rect(px, kWinW, kRectB, /*left*/ 0x00, /*right*/ 0xFF); // -> CYAN after anaglyph
		const int half = kRectA.extent.width / 2;
		for (int y = kRectA.offset.y; y < kRectA.offset.y + kRectA.extent.height; y++) {
			for (int x = kRectA.offset.x; x < kRectA.offset.x + kRectA.extent.width; x++) {
				const bool left = (x - kRectA.offset.x) < half;
				put_px(px, kWinW, x, y, left ? 0xFF : 0x00, 0x00, left ? 0x00 : 0xFF);
			}
		}
		if (!create_exported_image(vk, kWinW, kWinH, lin) || !upload_and_release(vk, lin, px)) {
			LOG("lift FAIL: input image setup");
			lift_ok = false;
		}
	}

	if (lift_ok) {
		XrLiftOptionsDXR opt = {XR_TYPE_LIFT_OPTIONS_DXR};
		opt.convergence = XR_LIFT_CONVERGENCE_AUTO_DXR;
		opt.strength = 1.0f;
		opt.inpaint = XR_TRUE;
		opt.viewpointSource = XR_LIFT_VIEWPOINT_SOURCE_TRACKED_DXR;
		opt.viewCount = 2;
		XrWeaveRectLiftDXR lr = {XR_TYPE_WEAVE_RECT_LIFT_DXR};
		lr.next = &opt;
		lr.rectIndex = 0; // rect A
		lr.stream = stream;
		XrWeaveSubmitLiftRectsDXR lifts = {XR_TYPE_WEAVE_SUBMIT_LIFT_RECTS_DXR};
		lifts.liftCount = 1;
		lifts.lifts = &lr;
		XrRect2Di rects[2] = {kRectA, kRectB};
		XrWeaveSubmitRectsDXR lbatch = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_RECTS_DXR};
		lbatch.next = &lifts;
		lbatch.rectCount = 2;
		lbatch.rects = rects;
		XrWeaveSubmitInfoDXR lsubmit = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
		lsubmit.next = &lbatch;
		lsubmit.inputTexture = (void *)(intptr_t)lin.fd;
		lsubmit.firstChunk = XR_TRUE;
		const int kLiftFrames = 90; // ~1.5 s: results land well before
		int accepted = 0;
		Image lout;
		uint32_t lw = 0, lh = 0;
		for (int frame = 0; frame < kLiftFrames && lift_ok; frame++) {
			XrWeaveOutputDXR out = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DXR};
			XrResult r = pfn_submit(session, &lsubmit, &out);
			if (XR_FAILED(r)) {
				LOG("lift FAIL: xrWeaveSubmitDXR frame %d -> %d", frame, (int)r);
				lift_ok = false;
				break;
			}
			accepted++;
			lw = out.width;
			lh = out.height;
			if (out.weavedTexture != nullptr) {
				// The output reallocated (the v6 leg left it content-view sized): import the new one.
				if (lout.image != VK_NULL_HANDLE) {
					destroy_image(vk, lout);
				}
				if (!import_output_image(vk, (int)(intptr_t)out.weavedTexture, out.width, out.height,
				                         lout)) {
					close((int)(intptr_t)out.weavedTexture);
					LOG("lift FAIL: could not import the %ux%u output fd", out.width, out.height);
					lift_ok = false;
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(16));
		}
		LOG("lift submits: %d/%d accepted, output %ux%u (%s)", accepted, kLiftFrames, lw, lh,
		    lout.image != VK_NULL_HANDLE ? "new output fd" : "no new fd: the stage-A import");
		Image &sample_from = lout.image != VK_NULL_HANDLE ? lout : fallback_out;
		if (lift_ok && (sample_from.w != kWinW || sample_from.h != kWinH || lw != kWinW || lh != kWinH)) {
			LOG("lift FAIL: output %ux%u (import %ux%u), want %ux%u", lw, lh, sample_from.w, sample_from.h,
			    kWinW, kWinH);
			lift_ok = false;
		}
		std::vector<uint8_t> px;
		if (lift_ok && !readback(vk, sample_from, px)) {
			LOG("lift FAIL: readback");
			lift_ok = false;
		}
		if (lift_ok) {
			dump_ppm(px, kWinW, kWinH, dump_dir + "/weave_probe_linux_lift_output.ppm");
			const int qx = kRectA.offset.x + kRectA.extent.width / 4;
			const int qy = kRectA.offset.y + kRectA.extent.height / 2;
			uint8_t r, g, b, a;
			sample(px, kWinW, qx, qy, &r, &g, &b, &a);
			const bool red = r > 150 && g < 80 && b < 80;
			LOG("lift rect A quarter @(%d,%d) = (%u,%u,%u) want red (lifted 2D; magenta = woven as SBS) -> "
			    "%s",
			    qx, qy, r, g, b, red ? "OK" : "WRONG");
			lift_ok = red;
			const int bx = kRectB.offset.x + kRectB.extent.width / 2;
			const int by = kRectB.offset.y + kRectB.extent.height / 2;
			sample(px, kWinW, bx, by, &r, &g, &b, &a);
			const bool cyan = r < 80 && g > 150 && b > 150;
			LOG("lift rect B (not lifted) @(%d,%d) = (%u,%u,%u) want cyan -> %s", bx, by, r, g, b,
			    cyan ? "OK" : "WRONG");
			lift_ok = lift_ok && cyan;
		}
		if (lout.image != VK_NULL_HANDLE) {
			destroy_image(vk, lout);
		}
	}
	if (stream != XR_NULL_HANDLE) {
		pfn_destroy(stream);
	}
	if (lin.image != VK_NULL_HANDLE) {
		destroy_image(vk, lin);
	}
	lift_ok = span_bind(session, pfn_bind2, kWinOrigin.x, kWinOrigin.y, kWinW, kWinH) && lift_ok;
	if (service_log != nullptr) {
		std::this_thread::sleep_for(std::chrono::milliseconds(200)); // let the service flush its log
		lift_ok = lift_log_check(service_log, log_from) && lift_ok;
	}
	LOG("lift: %s", lift_ok ? "PASS" : "FAIL");
	return lift_ok;
}

/*
 *
 * --cursor: the weave-rect cursor (XR_DXR_cursor_depth v10, ADR-046 Amendment
 * 6).
 *
 */

//! One leg: @p frames submits with the request, then read the woven output
//! back.
struct CursorLeg
{
	const char *name;
	float disparity_px; //!< the content under the pointer, < 0 in front
	bool both;          //!< the v9 BOTH range flag
	bool texture;       //!< the TEXTURE carrier, else the default look
	int expect;         //!< +1 drawn crossed, -1 drawn uncrossed, 0 not drawn, 2
	                    //!< drawn (sign unchecked)
};

static bool
run_cursor(Vk &vk,
           XrSession session,
           PFN_xrWeaveSubmitDXR pfn_submit,
           Image &fallback_out,
           const std::string &dump_dir,
           bool sprite_dmabuf)
{
	bool ok = true;

	// The page: flat dark grey everywhere, rects A and B squeezed-SBS of
	// the same grey - so anything lit inside rect A is the cursor.
	Image cin;
	{
		std::vector<uint8_t> px((size_t)kWinW * kWinH * 4);
		for (uint32_t y = 0; y < kWinH; y++) {
			for (uint32_t x = 0; x < kWinW; x++) {
				put_px(px, kWinW, (int)x, (int)y, 32, 32, 32);
			}
		}
		if (!create_exported_image(vk, kWinW, kWinH, cin) || !upload_and_release(vk, cin, px)) {
			LOG("cursor FAIL: input image setup");
			return false;
		}
	}
	// The TEXTURE carrier: 32 x 32 opaque white (premultiplied ==
	// straight), hotspot at its centre, a stage-A OPAQUE_FD image like
	// every input.
	const int kSprite = 32;
	Image sprite;
	{
		std::vector<uint8_t> px((size_t)kSprite * kSprite * 4, 0xFF);
		if (!create_exported_image(vk, kSprite, kSprite, sprite) || !upload_and_release(vk, sprite, px)) {
			LOG("cursor FAIL: sprite image setup");
			destroy_image(vk, cin);
			return false;
		}
	}
	// --cursor-dmabuf: the same sprite as a dma-buf with the driver's modifier
	// (released to FOREIGN in GENERAL, as every dma-buf handed to the service).
	DmabufCtx dc;
	DmabufImage dsprite;
	Buffer dstaging;
	if (sprite_dmabuf) {
		dc.vk = &vk;
		bool dok = dc.dev.load(vk.phys, vk.device);
		if (dok) {
			VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
			cai.commandPool = vk.pool;
			cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
			cai.commandBufferCount = 1;
			VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
			dok = vkAllocateCommandBuffers(vk.device, &cai, &dc.up_cmd) == VK_SUCCESS &&
			      vkCreateFence(vk.device, &fci, nullptr, &dc.up_fence) == VK_SUCCESS;
		}
		dok = dok &&
		      weave_create_dmabuf_image(dc.dev, kSprite, kSprite, VK_FORMAT_B8G8R8A8_UNORM,
		                                kWeaveFourccARGB8888, false, dsprite) &&
		      create_buffer(vk, (VkDeviceSize)kSprite * kSprite * 4, dstaging);
		if (dok) {
			memset(dstaging.map, 0xFF, (size_t)kSprite * kSprite * 4);
			int unused = -1;
			dok = dmabuf_upload(dc, dsprite, dstaging, false, &unused);
		}
		if (!dok) {
			LOG("cursor FAIL: dma-buf sprite setup (the probe device needs the dma-buf extensions)");
			destroy_image(vk, sprite);
			destroy_image(vk, cin);
			return false;
		}
		LOG("cursor: the TEXTURE sprite is a dma-buf (fourcc 0x%08x modifier 0x%016llx stride %u), described "
		    "by "
		    "XrCursorDepthWeaveSpriteDmabufDescDXR chained FIRST on the submit",
		    dsprite.fourcc, (unsigned long long)dsprite.modifier, dsprite.stride);
	}

	const CursorLeg legs[] = {
	    {"FRONT_ONLY over content behind the glass (+60 px)", 60.0f, false, true, 0},
	    {"FRONT_ONLY over content in front (-60 px)", -60.0f, false, true, +1},
	    {"BOTH over content behind the glass (+60 px)", 60.0f, true, true, -1},
	    {"default look over content in front (-60 px)", -60.0f, false, false, 2},
	};
	Image cout_img;
	uint64_t held_generation = 0;
	int leg_index = 0;
	for (const CursorLeg &leg : legs) {
		leg_index++;
		XrRect2Di rects[2] = {kRectA, kRectB};
		XrCursorDepthWeaveRectDXR crect = {};
		crect.rectIndex = 0; // rect A
		crect.hasContent = XR_TRUE;
		crect.disparityPx = leg.disparity_px;
		crect.sampleUV = {0.5f, 0.5f}; // the scripted pointer: rect A's centre
		crect.flags = leg.both ? XR_CURSOR_DEPTH_RECT_RANGE_BOTH_BIT_DXR : 0u;
		// Generations: 1 = the texture, 2 = the default look.
		const uint64_t generation = leg.texture ? 1 : 2;
		XrCursorDepthWeaveStateDXR last = {(XrStructureType)XR_TYPE_CURSOR_DEPTH_WEAVE_STATE_DXR};
		uint32_t ow = 0, oh = 0;
		const int kFrames = 150; // ~2.4 s: the filter settles, also through the plane
		for (int frame = 0; frame < kFrames && ok; frame++) {
			XrCursorDepthWeaveRequestDXR creq = {(XrStructureType)XR_TYPE_CURSOR_DEPTH_WEAVE_REQUEST_DXR};
			creq.rectCount = 1;
			creq.rects = &crect;
			creq.sprite.generation = generation;
			if (!leg.texture) {
				creq.sprite.kind = XR_CURSOR_DEPTH_WEAVE_SPRITE_DEFAULT_DXR;
			} else if (held_generation == generation) {
				creq.sprite.kind = XR_CURSOR_DEPTH_WEAVE_SPRITE_KEEP_DXR;
			} else {
				// The payload, until the runtime reports it
				// holds it.
				creq.sprite.kind = XR_CURSOR_DEPTH_WEAVE_SPRITE_TEXTURE_DXR;
				creq.sprite.texture = (void *)(intptr_t)sprite.fd;
				creq.sprite.textureKind = XR_WEAVE_HANDLE_KIND_OPAQUE_FD_DXR;
				creq.sprite.extent = {kSprite, kSprite};
				creq.sprite.hotSpotPx = {(float)kSprite * 0.5f, (float)kSprite * 0.5f};
			}
			XrWeaveSubmitRectsDXR batch = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_RECTS_DXR};
			batch.next = &creq;
			batch.rectCount = 2;
			batch.rects = rects;
			XrWeaveSubmitInfoDXR submit = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
			submit.next = &batch;
			// The dma-buf carrier: its own descriptor type, deliberately chained
			// BEFORE the request (and the rects) - the order must not matter.
			XrCursorDepthWeaveSpriteDmabufDescDXR sdesc = {
			    (XrStructureType)XR_TYPE_CURSOR_DEPTH_WEAVE_SPRITE_DMABUF_DESC_DXR};
			if (sprite_dmabuf && creq.sprite.kind == XR_CURSOR_DEPTH_WEAVE_SPRITE_TEXTURE_DXR) {
				creq.sprite.texture = nullptr; // ignored with the descriptor
				creq.sprite.textureKind = XR_WEAVE_HANDLE_KIND_DMABUF_DXR;
				sdesc.fd = dsprite.fd; // stays ours
				sdesc.width = dsprite.w;
				sdesc.height = dsprite.h;
				sdesc.drmFourcc = dsprite.fourcc;
				sdesc.drmModifier = dsprite.modifier;
				sdesc.planeCount = 1;
				sdesc.offsets[0] = dsprite.offset;
				sdesc.strides[0] = dsprite.stride;
				sdesc.next = &batch;
				submit.next = &sdesc;
			}
			submit.inputTexture = (void *)(intptr_t)cin.fd;
			submit.firstChunk = XR_TRUE;
			XrCursorDepthWeaveStateDXR state = {(XrStructureType)XR_TYPE_CURSOR_DEPTH_WEAVE_STATE_DXR};
			XrWeaveOutputDXR out = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DXR};
			out.next = &state;
			const XrResult r = pfn_submit(session, &submit, &out);
			if (XR_FAILED(r)) {
				LOG("cursor FAIL: xrWeaveSubmitDXR leg %d "
				    "frame %d -> %d",
				    leg_index, frame, (int)r);
				ok = false;
				break;
			}
			held_generation = state.spriteGeneration;
			last = state;
			ow = out.width;
			oh = out.height;
			if (out.weavedTexture != nullptr) {
				if (cout_img.image != VK_NULL_HANDLE) {
					destroy_image(vk, cout_img);
				}
				if (!import_output_image(vk, (int)(intptr_t)out.weavedTexture, out.width, out.height,
				                         cout_img)) {
					close((int)(intptr_t)out.weavedTexture);
					LOG("cursor FAIL: could not import the "
					    "%ux%u output fd",
					    out.width, out.height);
					ok = false;
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(16));
		}
		if (!ok) {
			break;
		}
		Image &from = cout_img.image != VK_NULL_HANDLE ? cout_img : fallback_out;
		std::vector<uint8_t> px;
		if (from.w != kWinW || from.h != kWinH || ow != kWinW || oh != kWinH || !readback(vk, from, px)) {
			LOG("cursor FAIL: output %ux%u (import %ux%u), want "
			    "%ux%u, or readback failed",
			    ow, oh, from.w, from.h, kWinW, kWinH);
			ok = false;
			break;
		}
		char name[64];
		snprintf(name, sizeof(name), "/weave_probe_linux_cursor_%d.ppm", leg_index);
		dump_ppm(px, kWinW, kWinH, dump_dir + name);

		// Inside rect A the page is (32,32,32): the left view's sprite
		// lights RED (anaglyph: out.r = left.r), the right view's GREEN
		// + BLUE.
		double sum_l = 0, sum_r = 0;
		long n_l = 0, n_r = 0;
		for (int y = kRectA.offset.y; y < kRectA.offset.y + kRectA.extent.height; y++) {
			for (int x = kRectA.offset.x; x < kRectA.offset.x + kRectA.extent.width; x++) {
				uint8_t r, g, b, a;
				sample(px, kWinW, x, y, &r, &g, &b, &a);
				if (r > 90) {
					sum_l += x;
					n_l++;
				}
				if (g > 90) {
					sum_r += x;
					n_r++;
				}
			}
		}
		const bool lit = n_l > 0 && n_r > 0;
		const double sep = lit ? sum_l / (double)n_l - sum_r / (double)n_r : 0.0;
		const bool reported = (last.drawnRectMask & 1u) != 0;
		bool leg_ok;
		const char *want;
		switch (leg.expect) {
		case 0:
			want = "nothing drawn, mask 0";
			leg_ok = !reported && n_l == 0 && n_r == 0;
			break;
		case +1:
			want =
			    "drawn CROSSED (left copy right of the right "
			    "copy), mask bit 0, bounds set";
			leg_ok = reported && lit && sep > 2.0 && last.drawnBounds.extent.width > 0;
			break;
		case -1:
			want =
			    "drawn UNCROSSED (left copy left of the right "
			    "copy), mask bit 0, bounds set";
			leg_ok = reported && lit && sep < -2.0 && last.drawnBounds.extent.width > 0;
			break;
		default:
			want = "drawn, mask bit 0";
			leg_ok = reported && (n_l > 0 || n_r > 0);
			break;
		}
		LOG("cursor leg %d (%s): mask=0x%x generation=%llu "
		    "bounds=%d,%d %dx%d, left-view px %ld, right-view px "
		    "%ld, left - right = %+.1f px; want %s -> %s",
		    leg_index, leg.name, last.drawnRectMask, (unsigned long long)last.spriteGeneration,
		    last.drawnBounds.offset.x, last.drawnBounds.offset.y, last.drawnBounds.extent.width,
		    last.drawnBounds.extent.height, n_l, n_r, sep, want, leg_ok ? "OK" : "WRONG");
		ok = ok && leg_ok;
		if (leg.texture && last.spriteGeneration != 1) {
			LOG("cursor leg %d: the runtime does not hold the "
			    "TEXTURE sprite (generation %llu, want 1) -> WRONG",
			    leg_index, (unsigned long long)last.spriteGeneration);
			ok = false;
		}
	}
	if (cout_img.image != VK_NULL_HANDLE) {
		destroy_image(vk, cout_img);
	}
	if (sprite_dmabuf) {
		weave_destroy_dmabuf_image(vk.device, dsprite);
		destroy_buffer(vk, dstaging);
		vkDestroyFence(vk.device, dc.up_fence, nullptr);
	}
	destroy_image(vk, sprite);
	destroy_image(vk, cin);
	LOG("cursor: %s", ok ? "PASS" : "FAIL");
	return ok;
}

/*
 *
 * --windows (XR_DXR_weave v27, ADR-067): several weave windows of one session.
 *
 */

//! One window object of the --windows leg.
struct ProbeWindow
{
	XrWeaveWindowDXR handle = XR_NULL_HANDLE;
	uint32_t w = 0, h = 0;
	XrRect2Di rect = {};
	Image input[2]; //!< [0] weaves red in the rect, [1] cyan
	Image output;
	int outputs_received = 0;
};

//! Submit window @p pw with input @p which; reads the state, imports a new
//! output.
static bool
windows_submit(Vk &vk,
               XrSession session,
               PFN_xrWeaveSubmitDXR pfn_submit,
               ProbeWindow &pw,
               int which,
               uint32_t rect_count,
               XrWeaveWindowStateDXR *out_state)
{
	XrWeaveWindowSelectDXR select = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_SELECT_DXR};
	select.window = pw.handle;
	XrWeaveSubmitRectsDXR batch = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_RECTS_DXR};
	batch.next = &select;
	batch.rectCount = rect_count;
	batch.rects = &pw.rect;
	XrWeaveSubmitInfoDXR submit = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
	submit.next = &batch;
	submit.firstChunk = XR_TRUE;
	submit.inputTexture = (void *)(intptr_t)pw.input[which].fd;
	XrWeaveOutputWindowStateDXR state = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_WINDOW_STATE_DXR};
	XrWeaveOutputDXR out = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DXR};
	out.next = &state;
	XrResult r = pfn_submit(session, &submit, &out);
	if (XR_FAILED(r)) {
		LOG("FAIL: xrWeaveSubmitDXR for a window -> %d", (int)r);
		return false;
	}
	*out_state = state.state;
	if (state.state != XR_WEAVE_WINDOW_STATE_WOVEN_DXR) {
		if (out.weavedTexture != nullptr || out.width != 0 || out.height != 0) {
			LOG("FAIL: a submit that did not weave handed back an output");
			return false;
		}
		return true;
	}
	if (out.width != pw.w || out.height != pw.h) {
		LOG("FAIL: woven %ux%u for a %ux%u window (another window's output?)", out.width, out.height, pw.w,
		    pw.h);
		return false;
	}
	if (out.weavedTexture != nullptr) {
		if (pw.output.image != VK_NULL_HANDLE) {
			destroy_image(vk, pw.output);
		}
		if (!import_output_image(vk, (int)(intptr_t)out.weavedTexture, out.width, out.height, pw.output)) {
			LOG("FAIL: import of a window's woven output");
			return false;
		}
		pw.outputs_received++;
	}
	return true;
}

//! Is the centre of the window's rect red (else cyan) in its OWN output?
static bool
windows_check(Vk &vk, ProbeWindow &pw, bool want_red, const char *what, const std::string &dump)
{
	std::vector<uint8_t> px;
	if (pw.output.image == VK_NULL_HANDLE || !readback(vk, pw.output, px)) {
		LOG("FAIL: %s: no output to read back", what);
		return false;
	}
	if (!dump.empty()) {
		dump_ppm(px, pw.w, pw.h, dump);
	}
	if (!g_exact_pixels) {
		LOG("%s: colour check skipped (the display processor is not sim-display)", what);
		return true;
	}
	uint8_t r, g, b, a;
	sample(px, pw.w, pw.rect.offset.x + pw.rect.extent.width / 2, pw.rect.offset.y + pw.rect.extent.height / 2, &r,
	       &g, &b, &a);
	const bool ok = want_red ? (r > 150 && g < 80 && b < 80) : (r < 80 && g > 150 && b > 150);
	LOG("%s: rect centre = (%u,%u,%u) want %s -> %s", what, r, g, b, want_red ? "red" : "cyan",
	    ok ? "OK" : "WRONG");
	return ok;
}

/*!
 * Two window objects of different sizes, woven in turn with opposite patterns:
 * each must come back in its OWN output (size and pixels), whatever the other
 * one was last given. Then the rules: a call that names no window is refused, a
 * submit of no rect reports FLAT_EMPTY, the ninth window is refused, a
 * destroyed window's handle is dead. Run the SERVICE with
 * DXR_WEAVE_MULTI_WINDOW=1.
 */
static bool
run_windows(Vk &vk,
            XrInstance instance,
            XrSession session,
            PFN_xrWeaveBindWindow2DXR pfn_bind2,
            PFN_xrWeaveSubmitDXR pfn_submit,
            int frames,
            const std::string &dump_dir)
{
	PFN_xrCreateWeaveWindowDXR pfn_create = nullptr;
	PFN_xrDestroyWeaveWindowDXR pfn_destroy = nullptr;
	xrGetInstanceProcAddr(instance, "xrCreateWeaveWindowDXR", (PFN_xrVoidFunction *)&pfn_create);
	xrGetInstanceProcAddr(instance, "xrDestroyWeaveWindowDXR", (PFN_xrVoidFunction *)&pfn_destroy);
	if (pfn_create == nullptr || pfn_destroy == nullptr) {
		LOG("FAIL: xrCreateWeaveWindowDXR / xrDestroyWeaveWindowDXR did not "
		    "resolve (runtime before spec v27)");
		return false;
	}

	ProbeWindow win[2];
	win[0].w = kWinW;
	win[0].h = kWinH;
	win[0].rect = kRectA;
	win[1].w = 800;
	win[1].h = 600;
	win[1].rect = {{200, 150}, {400, 300}};
	const XrOffset2Di origin[2] = {kWinOrigin, {kWinOrigin.x + 300, kWinOrigin.y + 200}};
	bool pass = true;

	for (int i = 0; i < 2; i++) {
		XrWeaveWindowGeometryDXR geom = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_GEOMETRY_DXR};
		geom.windowOriginOnScreen = origin[i];
		geom.clientSize = {(int32_t)win[i].w, (int32_t)win[i].h};
		geom.displayId = -1;
		XrWeaveWindowCreateInfoDXR ci = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_CREATE_INFO_DXR};
		ci.next = &geom;
		// On Wayland this integer is the token the app put on its window.
		ci.windowHandle = (void *)(uintptr_t)(0x11 + i);
		XrResult r = pfn_create(session, &ci, &win[i].handle);
		if (XR_FAILED(r)) {
			LOG("FAIL: xrCreateWeaveWindowDXR #%d -> %d%s", i, (int)r,
			    r == XR_ERROR_FEATURE_UNSUPPORTED ? " (start the service with DXR_WEAVE_MULTI_WINDOW=1)"
			                                      : "");
			return false;
		}
		for (int p = 0; p < 2; p++) {
			std::vector<uint8_t> px((size_t)win[i].w * win[i].h * 4);
			for (uint32_t y = 0; y < win[i].h; y++) {
				for (uint32_t x = 0; x < win[i].w; x++) {
					put_px(px, win[i].w, (int)x, (int)y, 32, 32, 32);
				}
			}
			fill_sbs_rect(px, win[i].w, win[i].rect, p == 0 ? 0xFF : 0x00, p == 0 ? 0x00 : 0xFF);
			if (!create_exported_image(vk, win[i].w, win[i].h, win[i].input[p]) ||
			    !upload_and_release(vk, win[i].input[p], px)) {
				LOG("FAIL: input image setup for window %d", i);
				return false;
			}
		}
	}
	LOG("windows: created 2 window objects (%ux%u and %ux%u)", win[0].w, win[0].h, win[1].w, win[1].h);

	// A session with window objects has no implicit window: a bind and a submit
	// that name none are refused.
	{
		XrWeaveWindowGeometryDXR geom = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_GEOMETRY_DXR};
		geom.windowOriginOnScreen = kWinOrigin;
		geom.clientSize = {(int32_t)kWinW, (int32_t)kWinH};
		geom.displayId = -1;
		XrWeaveBindWindowInfoDXR bind = {(XrStructureType)XR_TYPE_WEAVE_BIND_WINDOW_INFO_DXR};
		bind.next = &geom;
		bind.windowHandle = (void *)(uintptr_t)0x1;
		XrResult r = pfn_bind2(session, &bind);
		LOG("windows: a bind without a window -> %d (%s)", (int)r, XR_FAILED(r) ? "refused, OK" : "ACCEPTED");
		pass = pass && XR_FAILED(r);

		XrWeaveSubmitRectsDXR batch = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_RECTS_DXR};
		batch.rectCount = 1;
		batch.rects = &win[0].rect;
		XrWeaveSubmitInfoDXR submit = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
		submit.next = &batch;
		submit.firstChunk = XR_TRUE;
		submit.inputTexture = (void *)(intptr_t)win[0].input[0].fd;
		XrWeaveOutputDXR out = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DXR};
		r = pfn_submit(session, &submit, &out);
		LOG("windows: a submit without a window -> %d (%s)", (int)r, XR_FAILED(r) ? "refused, OK" : "ACCEPTED");
		pass = pass && XR_FAILED(r);
	}

	// A window's display processor is created off the submit path: until it is
	// ready a submit answers FLAT_NOT_READY at once (and hands back no output).
	// Wait for both, at most 10 s.
	{
		int not_ready[2] = {0, 0};
		bool woven[2] = {false, false};
		for (int tries = 0; tries < 1000 && !(woven[0] && woven[1]); tries++) {
			for (int i = 0; i < 2; i++) {
				XrWeaveWindowStateDXR st = XR_WEAVE_WINDOW_STATE_MAX_ENUM_DXR;
				if (woven[i]) {
					continue;
				}
				if (!windows_submit(vk, session, pfn_submit, win[i], 0, 1, &st)) {
					return false;
				}
				if (st == XR_WEAVE_WINDOW_STATE_WOVEN_DXR) {
					woven[i] = true;
				} else if (st == XR_WEAVE_WINDOW_STATE_FLAT_NOT_READY_DXR) {
					not_ready[i]++;
				} else {
					LOG("FAIL: window %d: state %d while its engine comes up, want "
					    "FLAT_NOT_READY or WOVEN",
					    i, (int)st);
					return false;
				}
			}
			if (!(woven[0] && woven[1])) {
				usleep(10 * 1000);
			}
		}
		LOG("windows: both woven after %d / %d submits answered FLAT_NOT_READY "
		    "(0 = the engine was up before the first submit, or "
		    "DXR_WEAVE_WINDOW_ASYNC_DP=0)",
		    not_ready[0], not_ready[1]);
		if (!(woven[0] && woven[1])) {
			LOG("FAIL: a window was still FLAT_NOT_READY after 10 s");
			return false;
		}
	}

	// In turn, with opposite patterns that flip every round: window 0 weaves
	// red when window 1 weaves cyan, and the next round the other way.
	if (frames > 60) {
		frames = 60;
	}
	for (int frame = 0; frame < frames && pass; frame++) {
		const int which0 = frame & 1;
		const int which1 = 1 - which0;
		XrWeaveWindowStateDXR s0 = XR_WEAVE_WINDOW_STATE_MAX_ENUM_DXR, s1 = XR_WEAVE_WINDOW_STATE_MAX_ENUM_DXR;
		if (!windows_submit(vk, session, pfn_submit, win[0], which0, 1, &s0) ||
		    !windows_submit(vk, session, pfn_submit, win[1], which1, 1, &s1)) {
			return false;
		}
		if (s0 != XR_WEAVE_WINDOW_STATE_WOVEN_DXR || s1 != XR_WEAVE_WINDOW_STATE_WOVEN_DXR) {
			LOG("FAIL: frame %d: window states %d / %d, want WOVEN", frame, (int)s0, (int)s1);
			return false;
		}
		// Every round at first, then a sample: both outputs AFTER both submits,
		// so one window's weave landing in the other's output shows. Not the
		// first round: the first weave of a fresh engine comes back as one view
		// on this setup, for the implicit window too (run with --frames=1).
		if ((frame >= 1 && frame < 5) || frame == frames - 1) {
			char what[64];
			snprintf(what, sizeof(what), "frame %d window 0", frame);
			pass =
			    windows_check(vk, win[0], which0 == 0, what,
			                  frame == 1 ? dump_dir + "/weave_probe_linux_window0.ppm" : std::string()) &&
			    pass;
			snprintf(what, sizeof(what), "frame %d window 1", frame);
			pass =
			    windows_check(vk, win[1], which1 == 0, what,
			                  frame == 1 ? dump_dir + "/weave_probe_linux_window1.ppm" : std::string()) &&
			    pass;
		}
	}
	for (int i = 0; i < 2; i++) {
		if (win[i].outputs_received != 1) {
			LOG("FAIL: window %d was handed %d outputs, want exactly 1 (its own, "
			    "once)",
			    i, win[i].outputs_received);
			pass = false;
		}
	}

	// A submit of no rect: the window declares no 3D area.
	{
		XrWeaveWindowStateDXR s = XR_WEAVE_WINDOW_STATE_MAX_ENUM_DXR;
		const bool ok = windows_submit(vk, session, pfn_submit, win[1], 0, 0, &s) &&
		                s == XR_WEAVE_WINDOW_STATE_FLAT_EMPTY_DXR;
		LOG("windows: a submit of no rect -> state %d (%s)", (int)s, ok ? "FLAT_EMPTY, OK" : "WRONG");
		pass = pass && ok;
		// ... and it weaves again afterwards, window 0 untouched meanwhile.
		XrWeaveWindowStateDXR s1 = XR_WEAVE_WINDOW_STATE_MAX_ENUM_DXR;
		pass = windows_submit(vk, session, pfn_submit, win[1], 0, 1, &s1) &&
		       s1 == XR_WEAVE_WINDOW_STATE_WOVEN_DXR &&
		       windows_check(vk, win[1], true, "after empty, window 1", "") && pass;
	}

	// A window wholly off the screen the engine weaves on (a second monitor):
	// FLAT_NO_SCREEN, no output; back on the screen it weaves again. A window
	// object's geometry is given with a bind that selects it.
	{
		auto place = [&](XrOffset2Di at) {
			XrWeaveWindowSelectDXR select = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_SELECT_DXR};
			select.window = win[1].handle;
			XrWeaveWindowGeometryDXR geom = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_GEOMETRY_DXR};
			geom.next = &select;
			geom.windowOriginOnScreen = at;
			geom.clientSize = {(int32_t)win[1].w, (int32_t)win[1].h};
			geom.displayId = -1;
			XrWeaveBindWindowInfoDXR bind = {(XrStructureType)XR_TYPE_WEAVE_BIND_WINDOW_INFO_DXR};
			bind.next = &geom;
			bind.windowHandle = (void *)(uintptr_t)0x12;
			return pfn_bind2(session, &bind);
		};
		XrResult r = place({100000, 100000});
		XrWeaveWindowStateDXR s = XR_WEAVE_WINDOW_STATE_MAX_ENUM_DXR;
		bool ok = XR_SUCCEEDED(r) && windows_submit(vk, session, pfn_submit, win[1], 0, 1, &s) &&
		          s == XR_WEAVE_WINDOW_STATE_FLAT_NO_SCREEN_DXR;
		LOG("windows: window 1 moved off the screen (bind %d) -> state %d (%s)", (int)r, (int)s,
		    ok ? "FLAT_NO_SCREEN, OK" : "WRONG");
		pass = pass && ok;
		// ... window 0 is untouched by it ...
		XrWeaveWindowStateDXR s0 = XR_WEAVE_WINDOW_STATE_MAX_ENUM_DXR;
		pass = windows_submit(vk, session, pfn_submit, win[0], 0, 1, &s0) &&
		       s0 == XR_WEAVE_WINDOW_STATE_WOVEN_DXR &&
		       windows_check(vk, win[0], true, "window 1 off screen, window 0", "") && pass;
		// ... and window 1 weaves again where it was.
		r = place(origin[1]);
		s = XR_WEAVE_WINDOW_STATE_MAX_ENUM_DXR;
		ok = XR_SUCCEEDED(r) && windows_submit(vk, session, pfn_submit, win[1], 1, 1, &s) &&
		     s == XR_WEAVE_WINDOW_STATE_WOVEN_DXR &&
		     windows_check(vk, win[1], false, "back on the screen, window 1", "");
		LOG("windows: window 1 back on the screen (bind %d) -> state %d (%s)", (int)r, (int)s,
		    ok ? "WOVEN, OK" : "WRONG");
		pass = pass && ok;
	}

	// Views per window (ADR-067 section 6.4): a locate that selects a window is
	// framed for THAT window's rect, whichever window was submitted last.
	{
		XrReferenceSpaceCreateInfo rsci = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
		rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
		rsci.poseInReferenceSpace.orientation.w = 1.0f;
		XrSpace local = XR_NULL_HANDLE;
		bool ok = XR_SUCCEEDED(xrCreateReferenceSpace(session, &rsci, &local));
		XrFovf fov[2] = {};
		for (int i = 0; ok && i < 2; i++) {
			struct timespec ts;
			clock_gettime(CLOCK_MONOTONIC, &ts);
			XrWeaveWindowSelectDXR select = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_SELECT_DXR};
			select.window = win[i].handle;
			XrViewLocateInfo vli = {XR_TYPE_VIEW_LOCATE_INFO};
			vli.next = &select;
			vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
			vli.displayTime = (XrTime)ts.tv_sec * 1000000000LL + ts.tv_nsec;
			vli.space = local;
			XrViewDisplayRawDXR raw = {(XrStructureType)XR_TYPE_VIEW_DISPLAY_RAW_DXR};
			XrViewState vs = {XR_TYPE_VIEW_STATE};
			vs.next = &raw;
			XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
			uint32_t n = 0;
			XrResult r = xrLocateViews(session, &vli, &vs, 2, &n, views);
			// The raw block is filled only with XR_DXR_view_rig; without it the
			// field of view still tells the windows apart.
			const bool have_raw = raw.canvasRectPx.extent.width != 0;
			const bool px_ok = !have_raw || (raw.canvasRectPx.extent.width == (int32_t)win[i].w &&
			                                 raw.canvasRectPx.extent.height == (int32_t)win[i].h);
			ok = XR_SUCCEEDED(r) && n == 2 && px_ok;
			fov[i] = views[0].fov;
			LOG("windows: locate for window %d -> %d, canvas %dx%d px%s, left view "
			    "fov L=%.2f R=%.2f U=%.2f D=%.2f deg (%s)",
			    i, (int)r, raw.canvasRectPx.extent.width, raw.canvasRectPx.extent.height,
			    have_raw ? "" : " (no raw block)", (double)views[0].fov.angleLeft * 57.2958,
			    (double)views[0].fov.angleRight * 57.2958, (double)views[0].fov.angleUp * 57.2958,
			    (double)views[0].fov.angleDown * 57.2958, ok ? "its own rect, OK" : "WRONG");
		}
		if (ok) {
			const bool differ = fov[0].angleLeft != fov[1].angleLeft ||
			                    fov[0].angleRight != fov[1].angleRight || fov[0].angleUp != fov[1].angleUp;
			LOG("windows: the two windows' views %s", differ ? "differ, OK" : "are the SAME (WRONG)");
			ok = differ;
		}
		if (local != XR_NULL_HANDLE) {
			xrDestroySpace(local);
		}
		pass = pass && ok;
	}

	// The hardware 2D/3D event: once per SESSION, not per window. With no 3D
	// area left on the screen (both windows empty) the session is told 2D once;
	// with both weaving again, 3D once. (No other weaving client may run.)
	{
		auto drain = [&](int *last_3d) {
			int n = 0;
			for (;;) {
				XrEventDataBuffer ev = {XR_TYPE_EVENT_DATA_BUFFER};
				if (xrPollEvent(instance, &ev) != XR_SUCCESS) {
					break;
				}
				if (ev.type == XR_TYPE_EVENT_DATA_HARDWARE_DISPLAY_STATE_CHANGED_DXR) {
					n++;
					*last_3d =
					    ((const XrEventDataHardwareDisplayStateChangedDXR *)&ev)->hardwareDisplay3D
					        ? 1
					        : 0;
				}
			}
			return n;
		};
		// A real display processor reports what the panel does a few times a
		// second, so the event comes some time after the submits. Keep both
		// windows submitting (pattern w0/w1, rect_count) and polling for up to
		// 2 s until an event for want_3d arrives, then 0.5 s more: no second
		// event may follow. Returns the number of hardware-state events seen.
		auto wait_event = [&](int want_3d, int w0, int w1, int *last_3d) {
			const uint32_t rects = want_3d ? 1u : 0u;
			int n = 0;
			struct timespec t0, ts;
			clock_gettime(CLOCK_MONOTONIC, &t0);
			long settle_ms = -1;
			for (;;) {
				XrWeaveWindowStateDXR st;
				(void)windows_submit(vk, session, pfn_submit, win[0], w0, rects, &st);
				(void)windows_submit(vk, session, pfn_submit, win[1], w1, rects, &st);
				n += drain(last_3d);
				clock_gettime(CLOCK_MONOTONIC, &ts);
				const long ms = (ts.tv_sec - t0.tv_sec) * 1000 + (ts.tv_nsec - t0.tv_nsec) / 1000000;
				if (settle_ms < 0 && n > 0 && *last_3d == want_3d) {
					settle_ms = ms;
					LOG("windows: hardware-state event (%s) after %ld ms", want_3d ? "3D" : "2D", ms);
				}
				if ((settle_ms >= 0 && ms - settle_ms >= 500) || (settle_ms < 0 && ms >= 2000)) {
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(16));
			}
			return n;
		};
		int last = -1;
		(void)drain(&last); // whatever came before this leg
		XrWeaveWindowStateDXR s0 = XR_WEAVE_WINDOW_STATE_MAX_ENUM_DXR, s1 = XR_WEAVE_WINDOW_STATE_MAX_ENUM_DXR;
		bool ok = windows_submit(vk, session, pfn_submit, win[0], 0, 0, &s0) &&
		          windows_submit(vk, session, pfn_submit, win[1], 0, 0, &s1) &&
		          s0 == XR_WEAVE_WINDOW_STATE_FLAT_EMPTY_DXR && s1 == XR_WEAVE_WINDOW_STATE_FLAT_EMPTY_DXR;
		last = -1;
		int n = wait_event(0, 0, 0, &last);
		ok = ok && n == 1 && last == 0;
		LOG("windows: both windows empty -> %d hardware-state event(s), last %s "
		    "(%s)",
		    n, last == 0 ? "2D" : (last == 1 ? "3D" : "none"),
		    ok ? "one 2D event for the session, OK"
		       : "WRONG; on a real display processor this needs the display processor to act on the mask "
		         "content, an all-zero mask = no 3D area (plug-in PR pending)");
		pass = pass && ok;
		ok = windows_submit(vk, session, pfn_submit, win[0], 0, 1, &s0) &&
		     windows_submit(vk, session, pfn_submit, win[1], 1, 1, &s1) &&
		     windows_submit(vk, session, pfn_submit, win[0], 0, 1, &s0) &&
		     s0 == XR_WEAVE_WINDOW_STATE_WOVEN_DXR && s1 == XR_WEAVE_WINDOW_STATE_WOVEN_DXR;
		last = -1;
		n = wait_event(1, 0, 1, &last);
		ok = ok && n == 1 && last == 1;
		LOG("windows: both weaving again -> %d hardware-state event(s), last %s "
		    "(%s)",
		    n, last == 0 ? "2D" : (last == 1 ? "3D" : "none"),
		    ok ? "one 3D event for the session, OK" : "WRONG");
		pass = pass && ok;

		// #3194: a client that submits ONCE and then rests (a browser page that
		// went 2D paints nothing more) is still told. No submit while waiting:
		// the engine takes the confirming read on its own. Poll only, up to
		// 2 s for the event, then 0.5 s more: no second event may follow.
		auto wait_rest = [&](int want_3d, int *last_3d) {
			int n = 0;
			struct timespec t0, ts;
			clock_gettime(CLOCK_MONOTONIC, &t0);
			long settle_ms = -1;
			for (;;) {
				n += drain(last_3d);
				clock_gettime(CLOCK_MONOTONIC, &ts);
				const long ms = (ts.tv_sec - t0.tv_sec) * 1000 + (ts.tv_nsec - t0.tv_nsec) / 1000000;
				if (settle_ms < 0 && n > 0 && *last_3d == want_3d) {
					settle_ms = ms;
					LOG("windows: hardware-state event (%s) after %ld ms with no submit", want_3d ? "3D" : "2D",
					    ms);
				}
				if ((settle_ms >= 0 && ms - settle_ms >= 500) || (settle_ms < 0 && ms >= 2000)) {
					break;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(16));
			}
			return n;
		};
		(void)drain(&last);
		ok = windows_submit(vk, session, pfn_submit, win[0], 0, 0, &s0) &&
		     windows_submit(vk, session, pfn_submit, win[1], 0, 0, &s1) &&
		     s0 == XR_WEAVE_WINDOW_STATE_FLAT_EMPTY_DXR && s1 == XR_WEAVE_WINDOW_STATE_FLAT_EMPTY_DXR;
		last = -1;
		n = wait_rest(0, &last);
		ok = ok && n == 1 && last == 0;
		LOG("windows: both windows empty once, then resting -> %d hardware-state event(s), last %s (%s)", n,
		    last == 0 ? "2D" : (last == 1 ? "3D" : "none"),
		    ok ? "one 2D event without another submit, OK" : "WRONG (#3194: no read without a submit)");
		pass = pass && ok;
		ok = windows_submit(vk, session, pfn_submit, win[0], 0, 1, &s0) &&
		     windows_submit(vk, session, pfn_submit, win[1], 1, 1, &s1) &&
		     s0 == XR_WEAVE_WINDOW_STATE_WOVEN_DXR && s1 == XR_WEAVE_WINDOW_STATE_WOVEN_DXR;
		last = -1;
		n = wait_rest(1, &last);
		ok = ok && n == 1 && last == 1;
		LOG("windows: both weaving once, then resting -> %d hardware-state event(s), last %s (%s)", n,
		    last == 0 ? "2D" : (last == 1 ? "3D" : "none"),
		    ok ? "one 3D event without another submit, OK" : "WRONG (#3194: no read without a submit)");
		pass = pass && ok;
	}

	// The limit: XR_WEAVE_MAX_WINDOWS_DXR live windows, the next one is refused.
	{
		XrWeaveWindowDXR extra[XR_WEAVE_MAX_WINDOWS_DXR] = {};
		uint32_t made = 0;
		XrResult last = XR_SUCCESS;
		for (uint32_t i = 0; i < XR_WEAVE_MAX_WINDOWS_DXR; i++) {
			XrWeaveWindowGeometryDXR geom = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_GEOMETRY_DXR};
			geom.windowOriginOnScreen = kWinOrigin;
			geom.clientSize = {320, 240};
			geom.displayId = -1;
			XrWeaveWindowCreateInfoDXR ci = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_CREATE_INFO_DXR};
			ci.next = &geom;
			ci.windowHandle = (void *)(uintptr_t)(0x20 + i);
			last = pfn_create(session, &ci, &extra[made]);
			if (XR_FAILED(last)) {
				break;
			}
			made++;
		}
		const bool ok = made == XR_WEAVE_MAX_WINDOWS_DXR - 2 && last == XR_ERROR_LIMIT_REACHED;
		LOG("windows: %u more windows created, then %d (%s)", made, (int)last,
		    ok ? "XR_ERROR_LIMIT_REACHED at the limit, OK" : "WRONG");
		pass = pass && ok;
		for (uint32_t i = 0; i < made; i++) {
			pass = XR_SUCCEEDED(pfn_destroy(extra[i])) && pass;
		}
	}

	// Destroy window 0: window 1 keeps weaving, window 0's handle is dead.
	{
		XrWeaveWindowDXR dead = win[0].handle;
		pass = XR_SUCCEEDED(pfn_destroy(dead)) && pass;
		XrWeaveWindowStateDXR s = XR_WEAVE_WINDOW_STATE_MAX_ENUM_DXR;
		pass = windows_submit(vk, session, pfn_submit, win[1], 1, 1, &s) &&
		       s == XR_WEAVE_WINDOW_STATE_WOVEN_DXR &&
		       windows_check(vk, win[1], false, "after destroying window 0, window 1", "") && pass;
		XrResult r = pfn_destroy(dead);
		LOG("windows: destroying a destroyed window -> %d (%s)", (int)r,
		    XR_FAILED(r) ? "refused, OK" : "ACCEPTED");
		pass = pass && XR_FAILED(r);
		pass = XR_SUCCEEDED(pfn_destroy(win[1].handle)) && pass;
	}

	for (auto &pw : win) {
		for (auto &img : pw.input) {
			destroy_image(vk, img);
		}
		if (pw.output.image != VK_NULL_HANDLE) {
			destroy_image(vk, pw.output);
		}
	}
	return pass;
}

/*!
 * --windows-locate: a session that only LOCATES for its window objects. They
 * carry the handles and geometry of run_windows' two, so a `--windows` copy
 * running at the same time is "the session that weaves the same windows". A
 * window object that is never submitted has no display processor; its views
 * must follow the viewer of the session that weaves (the service log says
 * whose display processor answered, once per change).
 */
static bool
run_windows_locate(XrInstance instance, XrSession session, int seconds)
{
	PFN_xrCreateWeaveWindowDXR pfn_create = nullptr;
	PFN_xrDestroyWeaveWindowDXR pfn_destroy = nullptr;
	xrGetInstanceProcAddr(instance, "xrCreateWeaveWindowDXR", (PFN_xrVoidFunction *)&pfn_create);
	xrGetInstanceProcAddr(instance, "xrDestroyWeaveWindowDXR", (PFN_xrVoidFunction *)&pfn_destroy);
	if (pfn_create == nullptr || pfn_destroy == nullptr) {
		LOG("FAIL: xrCreateWeaveWindowDXR / xrDestroyWeaveWindowDXR did not resolve (runtime before spec v27)");
		return false;
	}
	const uint32_t size[2][2] = {{kWinW, kWinH}, {800, 600}};
	const XrOffset2Di origin[2] = {kWinOrigin, {kWinOrigin.x + 300, kWinOrigin.y + 200}};
	XrWeaveWindowDXR win[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
	for (int i = 0; i < 2; i++) {
		XrWeaveWindowGeometryDXR geom = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_GEOMETRY_DXR};
		geom.windowOriginOnScreen = origin[i];
		geom.clientSize = {(int32_t)size[i][0], (int32_t)size[i][1]};
		geom.displayId = -1;
		XrWeaveWindowCreateInfoDXR ci = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_CREATE_INFO_DXR};
		ci.next = &geom;
		ci.windowHandle = (void *)(uintptr_t)(0x11 + i); // run_windows' handles
		XrResult r = pfn_create(session, &ci, &win[i]);
		if (XR_FAILED(r)) {
			LOG("FAIL: xrCreateWeaveWindowDXR #%d -> %d%s", i, (int)r,
			    r == XR_ERROR_FEATURE_UNSUPPORTED ? " (start the service with DXR_WEAVE_MULTI_WINDOW=1)"
			                                      : "");
			return false;
		}
	}
	XrReferenceSpaceCreateInfo rsci = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
	rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
	rsci.poseInReferenceSpace.orientation.w = 1.0f;
	XrSpace local = XR_NULL_HANDLE;
	if (XR_FAILED(xrCreateReferenceSpace(session, &rsci, &local))) {
		LOG("FAIL: xrCreateReferenceSpace");
		return false;
	}
	LOG("windows-locate: 2 window objects created, never submitted; locating for %d s", seconds);

	bool pass = true;
	int locates = 0, failed = 0, wrong_canvas = 0;
	XrFovf first[2] = {};
	XrFovf last[2] = {};
	long last_tick_s = -1;
	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		if ((ts.tv_sec - t0.tv_sec) * 1000 + (ts.tv_nsec - t0.tv_nsec) / 1000000 >= (long)seconds * 1000) {
			break;
		}
		for (int i = 0; i < 2; i++) {
			XrWeaveWindowSelectDXR select = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_SELECT_DXR};
			select.window = win[i];
			XrViewLocateInfo vli = {XR_TYPE_VIEW_LOCATE_INFO};
			vli.next = &select;
			vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
			vli.displayTime = (XrTime)ts.tv_sec * 1000000000LL + ts.tv_nsec;
			vli.space = local;
			XrViewDisplayRawDXR raw = {(XrStructureType)XR_TYPE_VIEW_DISPLAY_RAW_DXR};
			XrViewState vs = {XR_TYPE_VIEW_STATE};
			vs.next = &raw;
			XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
			uint32_t n = 0;
			const XrResult r = xrLocateViews(session, &vli, &vs, 2, &n, views);
			locates++;
			if (XR_FAILED(r) || n != 2) {
				if (failed++ == 0) {
					LOG("windows-locate: locate for window %d -> %d (%u views)", i, (int)r, n);
				}
				continue;
			}
			// The raw block is filled only with XR_DXR_view_rig.
			if (raw.canvasRectPx.extent.width != 0 &&
			    (raw.canvasRectPx.extent.width != (int32_t)size[i][0] ||
			     raw.canvasRectPx.extent.height != (int32_t)size[i][1])) {
				wrong_canvas++;
			}
			if (locates <= 2) {
				first[i] = views[0].fov;
			}
			last[i] = views[0].fov;
			// Once a second, window 0's view: shows whether the views follow a
			// moving viewer over the run, not only at its two ends.
			const long el_ms = (ts.tv_sec - t0.tv_sec) * 1000 + (ts.tv_nsec - t0.tv_nsec) / 1000000;
			if (i == 0 && el_ms / 1000 != last_tick_s) {
				last_tick_s = el_ms / 1000;
				LOG("windows-locate: t=%2lds window 0 left view fov L=%.2f R=%.2f deg", last_tick_s,
				    (double)views[0].fov.angleLeft * 57.2958, (double)views[0].fov.angleRight * 57.2958);
			}
		}
		usleep(5 * 1000);
	}
	for (int i = 0; i < 2; i++) {
		LOG("windows-locate: window %d left view fov L=%.2f R=%.2f deg at the start, L=%.2f R=%.2f deg at the "
		    "end",
		    i, (double)first[i].angleLeft * 57.2958, (double)first[i].angleRight * 57.2958,
		    (double)last[i].angleLeft * 57.2958, (double)last[i].angleRight * 57.2958);
	}
	const bool differ = last[0].angleLeft != last[1].angleLeft || last[0].angleRight != last[1].angleRight ||
	                    last[0].angleUp != last[1].angleUp;
	LOG("windows-locate: %d locates, %d failed, %d framed for another size; the two windows' views %s", locates,
	    failed, wrong_canvas, differ ? "differ, OK" : "are the SAME (WRONG)");
	pass = locates > 0 && failed == 0 && wrong_canvas == 0 && differ;
	xrDestroySpace(local);
	for (int i = 0; i < 2; i++) {
		pass = XR_SUCCEEDED(pfn_destroy(win[i])) && pass;
	}
	return pass;
}


int
main(int argc, char **argv)
{
	int frames = 600;
	bool do_cursor = false;     // --cursor (XR_DXR_cursor_depth v10: the weave-rect cursor)
	bool cursor_dmabuf = false; // --cursor-dmabuf: ... with the sprite as a dma-buf
	long service_pid = 0;
	bool dmabuf = false, release_wait = true, force_linear = false, span2d = false, flat_regions = false;
	bool do_lift = false;           // --lift (XR_DXR_lift weave rects, ADR-053 P5 step C)
	bool do_windows = false;        // --windows (XR_DXR_weave v27: several windows per session)
	int windows_locate_s = 0;       // --windows-locate[=SECONDS]: locate for window objects, never submit
	const char *lift_log = nullptr; // --service-log=PATH: grep its "lift rect: stream" lines
	std::string dump_dir = "/tmp";
	if (const char *t = getenv("TMPDIR")) {
		dump_dir = t;
	}
	for (int i = 1; i < argc; i++) {
		if (strncmp(argv[i], "--frames=", 9) == 0) {
			frames = atoi(argv[i] + 9);
		} else if (strncmp(argv[i], "--hw2d-at=", 10) == 0) {
			g_hw2d_at = atoi(argv[i] + 10);
		} else if (strncmp(argv[i], "--hw3d-at=", 10) == 0) {
			g_hw3d_at = atoi(argv[i] + 10);
		} else if (strncmp(argv[i], "--service-pid=", 14) == 0) {
			service_pid = atol(argv[i] + 14);
		} else if (strncmp(argv[i], "--dump-dir=", 11) == 0) {
			dump_dir = argv[i] + 11;
		} else if (strcmp(argv[i], "--dmabuf") == 0) {
			dmabuf = true;
		} else if (strcmp(argv[i], "--no-release-wait") == 0) {
			release_wait = false; // negative control: must FAIL the pixel check
		} else if (strcmp(argv[i], "--linear") == 0) {
			force_linear = true; // LINEAR inputs instead of the driver's pick
		} else if (strcmp(argv[i], "--span2d") == 0) {
			span2d = true; // off-panel flat 2D (#1654 on the service path)
		} else if (strcmp(argv[i], "--flat-regions") == 0) {
			flat_regions = true; // spec-v8 flat regions painted flat (desktop Linux)
		} else if (strcmp(argv[i], "--cursor") == 0) {
			do_cursor = true;
		} else if (strcmp(argv[i], "--cursor-dmabuf") == 0) {
			do_cursor = true;
			cursor_dmabuf = true;
		} else if (strcmp(argv[i], "--lift") == 0) {
			do_lift = true;
		} else if (strcmp(argv[i], "--windows") == 0) {
			do_windows = true;
		} else if (strcmp(argv[i], "--windows-locate") == 0) {
			windows_locate_s = 6;
		} else if (strncmp(argv[i], "--windows-locate=", 17) == 0 && atoi(argv[i] + 17) > 0) {
			windows_locate_s = atoi(argv[i] + 17);
		} else if (strncmp(argv[i], "--service-log=", 14) == 0) {
			lift_log = argv[i] + 14;
		} else if (strncmp(argv[i], "--bind-origin=", 14) == 0 &&
		           sscanf(argv[i] + 14, "%d,%d", &kWinOrigin.x, &kWinOrigin.y) == 2) {
			// The bound windowOriginOnScreen (weave geometry frame:
			// device px, the window's monitor's logical origin x
			// its scale) — for checking the service's logged
			// panel-relative present origin on a real layout.
		} else if (strncmp(argv[i], "--bind-logical=", 15) == 0 &&
		           sscanf(argv[i] + 15, "%d,%d,%f", &g_bind_logical_origin.x, &g_bind_logical_origin.y,
		                  &g_bind_logical_scale) == 3) {
			g_bind_logical = true;
		} else if (strncmp(argv[i], "--move-to=", 10) == 0 && g_move_count < 4 &&
		           sscanf(argv[i] + 10, "%d,%d,%d,%d,%f", &g_moves[g_move_count].origin.x,
		                  &g_moves[g_move_count].origin.y, &g_moves[g_move_count].logical.x,
		                  &g_moves[g_move_count].logical.y, &g_moves[g_move_count].scale) == 5) {
			g_move_count++;
		} else {
			LOG("usage: %s [--frames=N] [--service-pid=PID] "
			    "[--dump-dir=DIR] [--dmabuf [--no-release-wait] "
			    "[--linear]] [--span2d] [--flat-regions] [--windows] [--windows-locate[=SECONDS]] [--lift "
			    "[--service-log=PATH]] [--bind-origin=X,Y] "
			    "[--bind-logical=LX,LY,SCALE] "
			    "[--move-to=X,Y,LX,LY,SCALE]... [--hw2d-at=N] [--hw3d-at=N]",
			    argv[0]);
			return 2;
		}
	}
	if (frames < 20) {
		frames = 20;
	}
	if (do_lift && (dmabuf || span2d || flat_regions)) {
		LOG("--lift runs on the stage-A run (not with --dmabuf / --span2d / --flat-regions)");
		return 2;
	}
	if (lift_log != nullptr && !do_lift) {
		LOG("--service-log needs --lift");
		return 2;
	}
	if (do_cursor && (dmabuf || span2d || flat_regions || do_lift)) {
		LOG("--cursor runs on the stage-A run (not with --dmabuf / "
		    "--span2d / --flat-regions / --lift)");
		return 2;
	}

	// ---- Instance with the weave + vulkan-enable extensions.
	uint32_t ext_count = 0;
	XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, 0, &ext_count, nullptr));
	std::vector<XrExtensionProperties> exts(ext_count, {XR_TYPE_EXTENSION_PROPERTIES});
	XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, ext_count, &ext_count, exts.data()));
	bool has_weave = false, has_vk = false, has_rig = false, has_display_info = false, has_lift = false;
	for (const auto &e : exts) {
		has_lift = has_lift || strcmp(e.extensionName, XR_DXR_LIFT_EXTENSION_NAME) == 0;
		has_weave = has_weave || strcmp(e.extensionName, XR_DXR_WEAVE_EXTENSION_NAME) == 0;
		has_vk = has_vk || strcmp(e.extensionName, XR_KHR_VULKAN_ENABLE_EXTENSION_NAME) == 0;
		has_rig = has_rig || strcmp(e.extensionName, XR_DXR_VIEW_RIG_EXTENSION_NAME) == 0;
		has_display_info = has_display_info || strcmp(e.extensionName, XR_DXR_DISPLAY_INFO_EXTENSION_NAME) == 0;
	}
	LOG("XR_DXR_weave:         %s", has_weave ? "AVAILABLE" : "NOT FOUND");
	LOG("XR_KHR_vulkan_enable: %s", has_vk ? "AVAILABLE" : "NOT FOUND");
	if (!has_weave || !has_vk) {
		return 1;
	}

	// XR_DXR_view_rig (optional): its XrViewDisplayRawDXR output routes
	// xrLocateViews through the server-side Kooima and reports the canvas the
	// service resolved — how the probe checks the weave-geometry window metrics.
	std::vector<const char *> enabled = {XR_KHR_VULKAN_ENABLE_EXTENSION_NAME, XR_DXR_WEAVE_EXTENSION_NAME};
	if (has_rig) {
		enabled.push_back(XR_DXR_VIEW_RIG_EXTENSION_NAME);
	}
	// XR_DXR_display_info: the panel the runtime reports. --span2d,
	// --flat-regions and --lift need its desktop rect; the locate check needs
	// its pixel pitch, because sim_display adopts the box's real panel and the
	// canvas in metres follows it (a 2880 px / 0.300 m panel is not sim_display's
	// 1920 px / 0.344 m default). Enabled whenever it is offered.
	if (span2d || flat_regions) {
		if (!has_display_info) {
			LOG("--span2d / --flat-regions need XR_DXR_display_info (the panel rect)");
			return 1;
		}
	}
	// XR_DXR_lift: --lift only, so the default run does not enable it. --lift
	// also reads the panel rect, to put rect A on the panel's axis (see run_lift).
	if (do_lift) {
		if (!has_lift || !has_display_info) {
			LOG("--lift needs XR_DXR_lift (%d) + XR_DXR_display_info (%d)", (int)has_lift,
			    (int)has_display_info);
			return 1;
		}
		enabled.push_back(XR_DXR_LIFT_EXTENSION_NAME);
	}
	if (has_display_info) {
		enabled.push_back(XR_DXR_DISPLAY_INFO_EXTENSION_NAME);
	}
	// --cursor only, so the default run's instance is unchanged.
	if (do_cursor) {
		bool has_cursor = false;
		uint32_t cursor_spec = 0;
		for (const auto &e : exts) {
			if (strcmp(e.extensionName, XR_DXR_CURSOR_DEPTH_EXTENSION_NAME) == 0) {
				has_cursor = true;
				cursor_spec = e.extensionVersion;
			}
		}
		LOG("XR_DXR_cursor_depth:  %s (specVersion %u; the Linux weave "
		    "engine draws from 10)",
		    has_cursor ? "AVAILABLE" : "NOT FOUND", cursor_spec);
		if (!has_cursor || cursor_spec < 10) {
			LOG("--cursor needs XR_DXR_cursor_depth specVersion >= "
			    "10");
			return 1;
		}
		enabled.push_back(XR_DXR_CURSOR_DEPTH_EXTENSION_NAME);
	}
	XrInstanceCreateInfo ici = {XR_TYPE_INSTANCE_CREATE_INFO};
	snprintf(ici.applicationInfo.applicationName, sizeof(ici.applicationInfo.applicationName), "%s",
	         "DXRWeaveProbeLinux");
	ici.applicationInfo.applicationVersion = 1;
	snprintf(ici.applicationInfo.engineName, sizeof(ici.applicationInfo.engineName), "%s", "None");
	ici.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
	ici.enabledExtensionCount = (uint32_t)enabled.size();
	ici.enabledExtensionNames = enabled.data();
	XrInstance instance = XR_NULL_HANDLE;
	// Timing lines ("timing: ...") give window creation time: this stamp to the first woven frame.
	LOG("timing: xrCreateInstance start %.3f ms", probe_now_ms());
	XR_CHECK(xrCreateInstance(&ici, &instance));

	XrSystemGetInfo sgi = {XR_TYPE_SYSTEM_GET_INFO};
	sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
	XrSystemId system_id = XR_NULL_SYSTEM_ID;
	XR_CHECK(xrGetSystem(instance, &sgi, &system_id));
	{
		XrSystemProperties sp = {XR_TYPE_SYSTEM_PROPERTIES};
		if (XR_SUCCEEDED(xrGetSystemProperties(instance, system_id, &sp))) {
			g_exact_pixels = strstr(sp.systemName, "Sim 3D Display") != nullptr;
			LOG("system '%s': %s", sp.systemName,
			    g_exact_pixels ? "sim-display, exact pixel checks on"
			                   : "not sim-display, colour checks on woven pixels are skipped (a real weave "
			                     "mixes the views in every pixel)");
		}
	}

	PanelRect panel;
	// Metres per panel pixel, the square pitch the runtime derives the weave
	// window's canvas from (multi_compositor_get_window_metrics: width in
	// metres / width in pixels). 0 = not reported.
	double panel_pitch_m = 0.0;
	if (has_display_info) {
		XrDisplayDesktopPositionDXR pos = {XR_TYPE_DISPLAY_DESKTOP_POSITION_DXR};
		XrDisplayInfoDXR di = {XR_TYPE_DISPLAY_INFO_DXR};
		di.next = &pos;
		XrSystemProperties props = {XR_TYPE_SYSTEM_PROPERTIES};
		props.next = &di;
		XR_CHECK(xrGetSystemProperties(instance, system_id, &props));
		panel.left = pos.left;
		panel.top = pos.top;
		panel.w = di.displayPixelWidth;
		panel.h = di.displayPixelHeight;
		if (di.displayPixelWidth > 0 && di.displaySizeMeters.width > 0.0f) {
			panel_pitch_m = (double)di.displaySizeMeters.width / (double)di.displayPixelWidth;
		}
		LOG("panel (XR_DXR_display_info): %ux%u px at (%d,%d), %.4fx%.4f m", panel.w, panel.h, panel.left,
		    panel.top, (double)di.displaySizeMeters.width, (double)di.displaySizeMeters.height);
		if ((span2d || flat_regions) && (panel.w < kWinW || panel.h < kWinH)) {
			LOG("--span2d: panel %ux%u is smaller than the %ux%u window", panel.w, panel.h, kWinW, kWinH);
			return 1;
		}
	}

	// ---- Headless Vulkan device per XR_KHR_vulkan_enable.
	PFN_xrGetVulkanGraphicsRequirementsKHR pfn_req = nullptr;
	PFN_xrGetVulkanInstanceExtensionsKHR pfn_iext = nullptr;
	PFN_xrGetVulkanDeviceExtensionsKHR pfn_dext = nullptr;
	PFN_xrGetVulkanGraphicsDeviceKHR pfn_gdev = nullptr;
	xrGetInstanceProcAddr(instance, "xrGetVulkanGraphicsRequirementsKHR", (PFN_xrVoidFunction *)&pfn_req);
	xrGetInstanceProcAddr(instance, "xrGetVulkanInstanceExtensionsKHR", (PFN_xrVoidFunction *)&pfn_iext);
	xrGetInstanceProcAddr(instance, "xrGetVulkanDeviceExtensionsKHR", (PFN_xrVoidFunction *)&pfn_dext);
	xrGetInstanceProcAddr(instance, "xrGetVulkanGraphicsDeviceKHR", (PFN_xrVoidFunction *)&pfn_gdev);
	if (pfn_req == nullptr || pfn_iext == nullptr || pfn_dext == nullptr || pfn_gdev == nullptr) {
		LOG("failed to resolve XR_KHR_vulkan_enable entry points");
		return 1;
	}
	XrGraphicsRequirementsVulkanKHR vk_req = {XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
	XR_CHECK(pfn_req(instance, system_id, &vk_req));

	uint32_t len = 0;
	pfn_iext(instance, system_id, 0, &len, nullptr);
	std::string iext_str(len, '\0');
	pfn_iext(instance, system_id, len, &len, iext_str.data());
	std::vector<std::string> iext_storage;
	split_exts(iext_str, iext_storage);
	std::vector<const char *> iexts;
	for (const auto &e : iext_storage) {
		iexts.push_back(e.c_str());
	}

	Vk vk;
	VkApplicationInfo app_info = {VK_STRUCTURE_TYPE_APPLICATION_INFO};
	app_info.pApplicationName = "DXRWeaveProbeLinux";
	app_info.apiVersion = VK_API_VERSION_1_1;
	VkInstanceCreateInfo vici = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
	vici.pApplicationInfo = &app_info;
	vici.enabledExtensionCount = (uint32_t)iexts.size();
	vici.ppEnabledExtensionNames = iexts.data();
	if (vkCreateInstance(&vici, nullptr, &vk.instance) != VK_SUCCESS) {
		LOG("vkCreateInstance failed");
		return 1;
	}
	XR_CHECK(pfn_gdev(instance, system_id, vk.instance, &vk.phys));
	{
		VkPhysicalDeviceIDProperties idp = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES};
		VkPhysicalDeviceProperties2 p2 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
		p2.pNext = &idp;
		vkGetPhysicalDeviceProperties2(vk.phys, &p2);
		char uuid[33] = {0};
		for (int i = 0; i < 16; i++) {
			snprintf(uuid + i * 2, 3, "%02x", idp.deviceUUID[i]);
		}
		LOG("probe GPU: %s (deviceUUID %s) — stage A needs the service on the same device",
		    p2.properties.deviceName, uuid);
	}
	vkGetPhysicalDeviceMemoryProperties(vk.phys, &vk.mem_props);

	uint32_t qf_count = 0;
	vkGetPhysicalDeviceQueueFamilyProperties(vk.phys, &qf_count, nullptr);
	std::vector<VkQueueFamilyProperties> qfs(qf_count);
	vkGetPhysicalDeviceQueueFamilyProperties(vk.phys, &qf_count, qfs.data());
	vk.qfi = UINT32_MAX;
	for (uint32_t i = 0; i < qf_count; i++) {
		if (qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
			vk.qfi = i;
			break;
		}
	}
	if (vk.qfi == UINT32_MAX) {
		LOG("no graphics queue family");
		return 1;
	}

	len = 0;
	pfn_dext(instance, system_id, 0, &len, nullptr);
	std::string dext_str(len, '\0');
	pfn_dext(instance, system_id, len, &len, dext_str.data());
	std::vector<std::string> dext_storage;
	split_exts(dext_str, dext_storage);
	// Stage A needs OPAQUE_FD export/import on the probe's device too; stage B
	// (--dmabuf) dma-buf + DRM modifiers, the foreign queue family and SYNC_FD
	// semaphores.
	std::vector<const char *> needs = {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME};
	if (dmabuf || cursor_dmabuf) {
		for (const char *e : {VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
		                      VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, VK_KHR_IMAGE_FORMAT_LIST_EXTENSION_NAME,
		                      VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME}) {
			needs.push_back(e);
		}
	}
	for (const char *need : needs) {
		bool have = false;
		for (const auto &e : dext_storage) {
			have = have || e == need;
		}
		if (!have) {
			dext_storage.push_back(need);
		}
	}
	std::vector<const char *> dexts;
	for (const auto &e : dext_storage) {
		dexts.push_back(e.c_str());
	}

	float prio = 1.0f;
	VkDeviceQueueCreateInfo qci = {VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
	qci.queueFamilyIndex = vk.qfi;
	qci.queueCount = 1;
	qci.pQueuePriorities = &prio;
	VkDeviceCreateInfo dci = {VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
	dci.queueCreateInfoCount = 1;
	dci.pQueueCreateInfos = &qci;
	dci.enabledExtensionCount = (uint32_t)dexts.size();
	dci.ppEnabledExtensionNames = dexts.data();
	if (vkCreateDevice(vk.phys, &dci, nullptr, &vk.device) != VK_SUCCESS) {
		LOG("vkCreateDevice failed");
		return 1;
	}
	vkGetDeviceQueue(vk.device, vk.qfi, 0, &vk.queue);
	vk.get_memory_fd = (PFN_vkGetMemoryFdKHR)vkGetDeviceProcAddr(vk.device, "vkGetMemoryFdKHR");
	if (vk.get_memory_fd == nullptr) {
		LOG("vkGetMemoryFdKHR unavailable");
		return 1;
	}
	{
		VkCommandPoolCreateInfo pci = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
		pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
		pci.queueFamilyIndex = vk.qfi;
		vkCreateCommandPool(vk.device, &pci, nullptr, &vk.pool);
		VkCommandBufferAllocateInfo cai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
		cai.commandPool = vk.pool;
		cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
		cai.commandBufferCount = 1;
		vkAllocateCommandBuffers(vk.device, &cai, &vk.cmd);
		VkFenceCreateInfo fci = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
		vkCreateFence(vk.device, &fci, nullptr, &vk.fence);
	}

	// ---- Forced-IPC session over the headless Vulkan device (no window binding).
	XrGraphicsBindingVulkanKHR vk_binding = {XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
	vk_binding.instance = vk.instance;
	vk_binding.physicalDevice = vk.phys;
	vk_binding.device = vk.device;
	vk_binding.queueFamilyIndex = vk.qfi;
	vk_binding.queueIndex = 0;
	XrSessionCreateInfo sci = {XR_TYPE_SESSION_CREATE_INFO};
	sci.next = &vk_binding;
	sci.systemId = system_id;
	XrSession session = XR_NULL_HANDLE;
	XR_CHECK(xrCreateSession(instance, &sci, &session));
	LOG("session created (IPC, headless Vulkan)");

	PFN_xrWeaveBindWindow2DXR pfn_bind2 = nullptr;
	PFN_xrWeaveSubmitDXR pfn_submit = nullptr;
	PFN_xrWeaveSnapWindowRectDXR pfn_snap = nullptr;
	xrGetInstanceProcAddr(instance, "xrWeaveBindWindow2DXR", (PFN_xrVoidFunction *)&pfn_bind2);
	xrGetInstanceProcAddr(instance, "xrWeaveSubmitDXR", (PFN_xrVoidFunction *)&pfn_submit);
	xrGetInstanceProcAddr(instance, "xrWeaveSnapWindowRectDXR", (PFN_xrVoidFunction *)&pfn_snap);
	PFN_xrWeaveSnapWindowGridDXR pfn_grid = nullptr; // spec v11 (#1723)
	xrGetInstanceProcAddr(instance, "xrWeaveSnapWindowGridDXR", (PFN_xrVoidFunction *)&pfn_grid);
	if (pfn_bind2 == nullptr || pfn_submit == nullptr || pfn_snap == nullptr || pfn_grid == nullptr) {
		LOG("failed to resolve weave entry points");
		return 1;
	}

	if (windows_locate_s > 0) {
		// Before any bind, as --windows: this session has window objects only.
		const bool pass = run_windows_locate(instance, session, windows_locate_s);
		xrDestroySession(session);
		xrDestroyInstance(instance);
		vkDestroyFence(vk.device, vk.fence, nullptr);
		vkDestroyCommandPool(vk.device, vk.pool, nullptr);
		vkDestroyDevice(vk.device, nullptr);
		vkDestroyInstance(vk.instance, nullptr);
		LOG("windows-locate: %s", pass ? "PASS" : "FAIL");
		return pass ? 0 : 1;
	}

	if (do_windows) {
		// Before any bind: a session weaves its implicit window or window
		// objects, never both.
		bool pass = run_windows(vk, instance, session, pfn_bind2, pfn_submit, frames, dump_dir);
		xrDestroySession(session);
		xrDestroyInstance(instance);
		vkDestroyFence(vk.device, vk.fence, nullptr);
		vkDestroyCommandPool(vk.device, vk.pool, nullptr);
		vkDestroyDevice(vk.device, nullptr);
		vkDestroyInstance(vk.instance, nullptr);
		LOG("windows: %s", pass ? "PASS" : "FAIL");
		return pass ? 0 : 1;
	}

	// Bind a fake window id (recorded only) + the geometry stage A needs.
	XrWeaveWindowGeometryDXR geom = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_GEOMETRY_DXR};
	geom.windowOriginOnScreen = kWinOrigin;
	geom.clientSize = {(int32_t)kWinW, (int32_t)kWinH};
	geom.displayId = -1;
	XrWeaveWindowLogicalOriginDXR logical = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_LOGICAL_ORIGIN_DXR};
	logical.logicalOrigin = g_bind_logical_origin;
	logical.scale = g_bind_logical_scale;
	if (g_bind_logical) {
		geom.next = &logical;
	}
	XrWeaveBindWindowInfoDXR bind = {(XrStructureType)XR_TYPE_WEAVE_BIND_WINDOW_INFO_DXR};
	bind.next = &geom;
	bind.windowHandle = (void *)(uintptr_t)0x1;
	XR_CHECK(pfn_bind2(session, &bind));
	LOG("bound fake window 0x1 at (%d,%d) %ux%u%s", kWinOrigin.x, kWinOrigin.y, kWinW, kWinH,
	    g_bind_logical ? " (+ v12 logical origin)" : "");

	if (flat_regions) {
		PFN_xrWeaveSetScreenFlatRegionsDXR pfn_set_flat = nullptr;
		xrGetInstanceProcAddr(instance, "xrWeaveSetScreenFlatRegionsDXR", (PFN_xrVoidFunction *)&pfn_set_flat);
		bool pass = pfn_set_flat != nullptr &&
		            run_flat_regions(vk, session, pfn_bind2, pfn_submit, pfn_set_flat, panel, dump_dir);
		if (pfn_set_flat == nullptr) {
			LOG("FAIL: xrWeaveSetScreenFlatRegionsDXR did not resolve");
		}
		xrDestroySession(session);
		xrDestroyInstance(instance);
		vkDestroyFence(vk.device, vk.fence, nullptr);
		vkDestroyCommandPool(vk.device, vk.pool, nullptr);
		vkDestroyDevice(vk.device, nullptr);
		vkDestroyInstance(vk.instance, nullptr);
		LOG("flat-regions: %s", pass ? "PASS" : "FAIL");
		return pass ? 0 : 1;
	}

	if (span2d) {
		bool pass = run_span2d(vk, session, pfn_bind2, pfn_submit, panel, dump_dir);
		xrDestroySession(session);
		xrDestroyInstance(instance);
		vkDestroyFence(vk.device, vk.fence, nullptr);
		vkDestroyCommandPool(vk.device, vk.pool, nullptr);
		vkDestroyDevice(vk.device, nullptr);
		vkDestroyInstance(vk.instance, nullptr);
		LOG("span2d: %s", pass ? "PASS" : "FAIL");
		return pass ? 0 : 1;
	}

	if (dmabuf) {
		bool pass = run_dmabuf(vk, session, pfn_submit, frames, service_pid, release_wait, force_linear, dump_dir);
		xrDestroySession(session);
		xrDestroyInstance(instance);
		vkDestroyFence(vk.device, vk.fence, nullptr);
		vkDestroyCommandPool(vk.device, vk.pool, nullptr);
		vkDestroyDevice(vk.device, nullptr);
		vkDestroyInstance(vk.instance, nullptr);
		if (!release_wait) {
			// The negative control is EXPECTED to fail the pixel check.
			LOG("%s", pass ? "NEGATIVE CONTROL DID NOT FAIL (the race did not show)" : "FAIL (expected: negative control)");
			return pass ? 0 : 1;
		}
		LOG("%s", pass ? "PASS" : "FAIL");
		return pass ? 0 : 1;
	}

	// ---- Inputs: two identical window-sized squeezed-SBS images + the overlay.
	std::vector<uint8_t> in_px((size_t)kWinW * kWinH * 4);
	for (uint32_t y = 0; y < kWinH; y++) { // dark-gray background
		for (uint32_t x = 0; x < kWinW; x++) {
			put_px(in_px, kWinW, (int)x, (int)y, 32, 32, 32);
		}
	}
	fill_sbs_rect(in_px, kWinW, kRectA, /*left*/ 0xFF, /*right*/ 0x00); // -> RED after anaglyph
	fill_sbs_rect(in_px, kWinW, kRectB, /*left*/ 0x00, /*right*/ 0xFF); // -> CYAN after anaglyph

	std::vector<uint8_t> ov_px((size_t)kWinW * kWinH * 4, 0); // transparent premul field
	for (int y = kOverlayBar.offset.y; y < kOverlayBar.offset.y + kOverlayBar.extent.height; y++) {
		for (int x = kOverlayBar.offset.x; x < kOverlayBar.offset.x + kOverlayBar.extent.width; x++) {
			put_px(ov_px, kWinW, x, y, 230, 13, 230, 255); // opaque magenta (premul == straight)
		}
	}

	Image input[2], overlay;
	for (auto &img : input) {
		if (!create_exported_image(vk, kWinW, kWinH, img) || !upload_and_release(vk, img, in_px)) {
			LOG("FAIL: input image setup");
			return 1;
		}
	}
	if (!create_exported_image(vk, kWinW, kWinH, overlay) || !upload_and_release(vk, overlay, ov_px)) {
		LOG("FAIL: overlay image setup");
		return 1;
	}
	LOG("inputs exported as OPAQUE_FD fds %d/%d, overlay fd %d", input[0].fd, input[1].fd, overlay.fd);

	// ---- Batched submits (spec v3) + v5 firstChunk + v4 overlay.
	XrRect2Di rects[2] = {kRectA, kRectB};
	XrWeaveSubmitOverlaysDXR ov = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_OVERLAYS_DXR};
	ov.overlayTexture = (void *)(intptr_t)overlay.fd;
	ov.rectCount = 0; // whole-atlas composite (premul alpha authoritative)
	XrWeaveSubmitRectsDXR batch = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_RECTS_DXR};
	batch.next = &ov;
	batch.rectCount = 2;
	batch.rects = rects;
	XrWeaveSubmitInfoDXR submit = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
	submit.next = &batch;
	submit.firstChunk = XR_TRUE;

	int out_fd = -1;
	uint32_t out_w = 0, out_h = 0;
	uint64_t last_fv = 0;
	int probe_fds_early = -1, svc_fds_early = -1;
	bool pass = true;
	double submit_sum_ms = 0.0, submit_max_ms = 0.0;
	int submit_n = 0;
	PFN_xrRequestDisplayModeDXR pfn_hwmode = nullptr;
	xrGetInstanceProcAddr(instance, "xrRequestDisplayModeDXR", (PFN_xrVoidFunction *)&pfn_hwmode);
	for (int frame = 0; frame < frames; frame++) {
		if ((frame == g_hw2d_at || frame == g_hw3d_at) && pfn_hwmode != nullptr) {
			const XrDisplayModeDXR m = frame == g_hw2d_at ? XR_DISPLAY_MODE_2D_DXR : XR_DISPLAY_MODE_3D_DXR;
			const double t = probe_now_ms();
			const XrResult hr = pfn_hwmode(session, m);
			LOG("frame %d: xrRequestDisplayModeDXR(%s) -> %d at %.3f ms", frame,
			    m == XR_DISPLAY_MODE_2D_DXR ? "2D" : "3D", (int)hr, t);
		}
		// Alternate the two inputs: a rotating pool must hit the cache, not re-import.
		submit.inputTexture = (void *)(intptr_t)input[frame & 1].fd;
		// --move-to: the window moves between frames, as a dragged window does.
		for (int m = 0; m < g_move_count; m++) {
			if (frame != (frames * (m + 1)) / (g_move_count + 1)) {
				continue;
			}
			XrWeaveWindowGeometryDXR mg = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_GEOMETRY_DXR};
			mg.windowOriginOnScreen = g_moves[m].origin;
			mg.clientSize = {(int32_t)kWinW, (int32_t)kWinH};
			mg.displayId = -1;
			XrWeaveWindowLogicalOriginDXR ml = {(XrStructureType)XR_TYPE_WEAVE_WINDOW_LOGICAL_ORIGIN_DXR};
			ml.logicalOrigin = g_moves[m].logical;
			ml.scale = g_moves[m].scale;
			mg.next = &ml;
			XrWeaveBindWindowInfoDXR mb = {(XrStructureType)XR_TYPE_WEAVE_BIND_WINDOW_INFO_DXR};
			mb.next = &mg;
			mb.windowHandle = (void *)(uintptr_t)0x1;
			if (XR_FAILED(pfn_bind2(session, &mb))) {
				LOG("FAIL: --move-to re-bind at frame %d", frame);
				pass = false;
			}
			LOG("frame %d: moved the window to (%d,%d) logical (%d,%d) @ %.4f", frame, g_moves[m].origin.x,
			    g_moves[m].origin.y, g_moves[m].logical.x, g_moves[m].logical.y, (double)g_moves[m].scale);
		}
		XrWeaveOutputDXR out = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DXR};
		const double submit_t0 = probe_now_ms();
		XrResult r = pfn_submit(session, &submit, &out);
		const double submit_ms = probe_now_ms() - submit_t0;
		// The submit is synchronous (it returns the woven output), so its wall time is the
		// service's weave turnaround for this window, GPU queueing included. One line per
		// 2000 frames: average and worst.
		if (frame == 0) {
			LOG("timing: first woven frame at %.3f ms (submit %.2f ms)", submit_t0 + submit_ms, submit_ms);
		} else {
			submit_sum_ms += submit_ms;
			submit_max_ms = submit_ms > submit_max_ms ? submit_ms : submit_max_ms;
			submit_n++;
		}
		if (submit_n > 0 && (submit_n == 2000 || frame == frames - 1)) {
			LOG("timing: submit avg %.3f ms, max %.2f ms over %d frames", submit_sum_ms / submit_n,
			    submit_max_ms, submit_n);
			submit_sum_ms = submit_max_ms = 0.0;
			submit_n = 0;
		}
		if (XR_FAILED(r)) {
			LOG("FAIL: xrWeaveSubmitDXR frame %d -> %d", frame, (int)r);
			return 1;
		}
		if (out.weavedTexture != nullptr) {
			if (out_fd >= 0) {
				LOG("FAIL: a second output fd was handed back at frame %d without a resize", frame);
				pass = false;
				close((int)(intptr_t)out.weavedTexture);
			} else {
				out_fd = (int)(intptr_t)out.weavedTexture;
			}
		}
		if (out.fenceValue <= last_fv) {
			LOG("FAIL: fenceValue not monotonic (%llu after %llu)", (unsigned long long)out.fenceValue,
			    (unsigned long long)last_fv);
			pass = false;
		}
		last_fv = out.fenceValue;
		out_w = out.width;
		out_h = out.height;
		if (frame == 0) {
			LOG("frame 0: woven %ux%u, output fd=%d, fence=%p fenceValue=%llu, eyes=%u (valid=%d "
			    "tracking=%d) [%.3f,%.3f,%.3f]",
			    out.width, out.height, out_fd, out.fence, (unsigned long long)out.fenceValue, out.eyeCount,
			    (int)out.eyesValid, (int)out.eyesTracking, (double)out.eyes[0].x, (double)out.eyes[0].y,
			    (double)out.eyes[0].z);
		}
		if (frame == 10) {
			probe_fds_early = count_fds(0);
			svc_fds_early = service_pid > 0 ? count_fds(service_pid) : -1;
		}
	}
	int probe_fds_late = count_fds(0);
	int svc_fds_late = service_pid > 0 ? count_fds(service_pid) : -1;
	LOG("fd counts over %d frames: probe %d -> %d, service(pid %ld) %d -> %d", frames, probe_fds_early,
	    probe_fds_late, service_pid, svc_fds_early, svc_fds_late);
	if (probe_fds_late != probe_fds_early || svc_fds_late != svc_fds_early) {
		LOG("FAIL: fd count grew");
		pass = false;
	}

	if (out_fd < 0) {
		LOG("FAIL: no woven output fd was handed back");
		return 1;
	}
	if (out_w != kWinW || out_h != kWinH) {
		LOG("FAIL: output dims %ux%u != window dims %ux%u", out_w, out_h, kWinW, kWinH);
		return 1;
	}

	// ---- Import the woven output on OUR device and verify the anaglyph weave.
	Image output;
	if (!import_output_image(vk, out_fd, out_w, out_h, output)) {
		LOG("FAIL: could not import the woven output fd (OPAQUE_FD, same device)");
		return 1;
	}
	out_fd = -1; // consumed by the import
	std::vector<uint8_t> px;
	if (!readback(vk, output, px)) {
		LOG("FAIL: readback");
		return 1;
	}
	dump_ppm(px, out_w, out_h, dump_dir + "/weave_probe_linux_output.ppm");

	struct Check
	{
		const char *name;
		int x, y;
		bool want_red; // else cyan
	} checks[] = {
	    {"rectA(red)", kRectA.offset.x + kRectA.extent.width / 2, kRectA.offset.y + kRectA.extent.height / 2, true},
	    {"rectB(cyan)", kRectB.offset.x + kRectB.extent.width / 2, kRectB.offset.y + kRectB.extent.height / 2,
	     false},
	};
	for (const auto &c : checks) {
		uint8_t r, g, b, a;
		sample(px, out_w, c.x, c.y, &r, &g, &b, &a);
		bool ok = c.want_red ? (r > 150 && g < 80 && b < 80) : (r < 80 && g > 150 && b > 150);
		LOG("%s @(%d,%d) = (%u,%u,%u,a=%u) -> %s", c.name, c.x, c.y, r, g, b, a, ok ? "OK" : "WRONG");
		pass = pass && ok;
	}
	{
		int bx = kOverlayBar.offset.x + kOverlayBar.extent.width / 2;
		int by = kOverlayBar.offset.y + kOverlayBar.extent.height / 2;
		uint8_t r, g, b, a;
		sample(px, out_w, bx, by, &r, &g, &b, &a);
		bool ok = (r > 150 && b > 150 && g < 80 && a > 200);
		LOG("v4 overlay bar @(%d,%d) = (%u,%u,%u,a=%u) want magenta+opaque -> %s", bx, by, r, g, b, a,
		    ok ? "OK" : "WRONG");
		pass = pass && ok;
	}
	{
		uint8_t r, g, b, a;
		sample(px, out_w, 10, 10, &r, &g, &b, &a);
		bool ok = (a < 40);
		LOG("v5 firstChunk gap @(10,10) alpha=%u want ~0 -> %s", a, ok ? "OK" : "WRONG");
		pass = pass && ok;
		int tx = kRectA.offset.x + kRectA.extent.width / 2;
		int ty = kRectA.offset.y + kRectA.extent.height / 2;
		sample(px, out_w, tx, ty, &r, &g, &b, &a);
		ok = (a > 200);
		LOG("v5 firstChunk tile @(%d,%d) alpha=%u want ~255 -> %s", tx, ty, a, ok ? "OK" : "WRONG");
		pass = pass && ok;
	}

	// ---- Resize race on stage A (see stale_check). The plain-handle wire
	// carries no overlay size, so the service recovers it two ways, and both
	// are exercised: (1) an fd it has never seen whose allocation is too small
	// for the window (a 960x540 overlay under the 1280x720 window), (2) an fd
	// it has already imported at another size (the 1280x720 overlay after the
	// window grew to 1600x900 — an allocation never changes size). Each must
	// be ignored (accepted, woven, nothing of it composited) and the matching
	// overlay composited again right after.
	{
		const uint32_t big_w = 1600, big_h = 900;
		Image stale, big_in, big_ov, cur_out;
		bool sok = create_exported_image(vk, kStaleW, kStaleH, stale) &&
		           upload_and_release(vk, stale, stale_overlay_pixels(kStaleW, kStaleH));
		if (sok) {
			std::vector<uint8_t> bpx((size_t)big_w * big_h * 4);
			for (uint32_t y = 0; y < big_h; y++) {
				for (uint32_t x = 0; x < big_w; x++) {
					put_px(bpx, big_w, (int)x, (int)y, 32, 32, 32);
				}
			}
			fill_sbs_rect(bpx, big_w, kRectA, 0xFF, 0x00);
			fill_sbs_rect(bpx, big_w, kRectB, 0x00, 0xFF);
			std::vector<uint8_t> bov((size_t)big_w * big_h * 4, 0);
			for (int y = kOverlayBar.offset.y; y < kOverlayBar.offset.y + kOverlayBar.extent.height; y++) {
				for (int x = kOverlayBar.offset.x; x < kOverlayBar.offset.x + kOverlayBar.extent.width;
				     x++) {
					put_px(bov, big_w, x, y, 230, 13, 230, 255);
				}
			}
			sok = create_exported_image(vk, big_w, big_h, big_in) && upload_and_release(vk, big_in, bpx) &&
			      create_exported_image(vk, big_w, big_h, big_ov) && upload_and_release(vk, big_ov, bov);
		}
		// The probe's current import of the woven output (1280x720).
		cur_out = output;
		output = Image{};
		struct Step
		{
			const char *what;
			uint32_t win_w, win_h; //!< bound geometry (and so the inferred input) for this step
			Image *in;
			Image *ov;
			bool want_bar;
		} steps[] = {
		    {"stage A, never-seen 960x540 overlay under 1280x720 (allocation too small)", kWinW, kWinH,
		     &input[0], &stale, false},
		    {"stage A, matching 1280x720 overlay again", kWinW, kWinH, &input[0], &overlay, true},
		    {"stage A, cached 1280x720 overlay under 1600x900 (known size)", big_w, big_h, &big_in, &overlay,
		     false},
		    {"stage A, matching 1600x900 overlay", big_w, big_h, &big_in, &big_ov, true},
		    {"stage A, back to 1280x720 with the 1280x720 overlay", kWinW, kWinH, &input[0], &overlay, true},
		};
		uint32_t bound_w = kWinW, bound_h = kWinH;
		for (const Step &s : steps) {
			if (!sok) {
				break;
			}
			if (s.win_w != bound_w || s.win_h != bound_h) {
				if (!span_bind(session, pfn_bind2, kWinOrigin.x, kWinOrigin.y, s.win_w, s.win_h)) {
					sok = false;
					break;
				}
				bound_w = s.win_w;
				bound_h = s.win_h;
			}
			XrWeaveSubmitOverlaysDXR sov = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_OVERLAYS_DXR};
			sov.overlayTexture = (void *)(intptr_t)s.ov->fd;
			XrWeaveSubmitRectsDXR sb = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_RECTS_DXR};
			sb.next = &sov;
			sb.rectCount = 2;
			sb.rects = rects;
			XrWeaveSubmitInfoDXR ss = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
			ss.next = &sb;
			ss.firstChunk = XR_TRUE;
			ss.inputTexture = (void *)(intptr_t)s.in->fd;
			XrWeaveOutputDXR so = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DXR};
			const XrResult r = pfn_submit(session, &ss, &so);
			if (XR_FAILED(r)) {
				LOG("FAIL: stale overlay: %s: submit REFUSED (%d) — a size mismatch must not refuse", s.what,
				    (int)r);
				sok = false;
				break;
			}
			if (so.weavedTexture != nullptr) {
				// The output reallocated (the window size changed): re-import it.
				destroy_image(vk, cur_out);
				if (!import_output_image(vk, (int)(intptr_t)so.weavedTexture, so.width, so.height, cur_out)) {
					close((int)(intptr_t)so.weavedTexture);
					LOG("FAIL: stale overlay: re-import of the %ux%u output", so.width, so.height);
					sok = false;
					break;
				}
			}
			if (cur_out.w != s.win_w || cur_out.h != s.win_h) {
				LOG("FAIL: stale overlay: output %ux%u, want %ux%u", cur_out.w, cur_out.h, s.win_w, s.win_h);
				sok = false;
				break;
			}
			std::vector<uint8_t> spx;
			sok = readback(vk, cur_out, spx) && stale_check(spx, cur_out.w, true, s.want_bar, s.what);
		}
		if (bound_w != kWinW || bound_h != kWinH) {
			sok = span_bind(session, pfn_bind2, kWinOrigin.x, kWinOrigin.y, kWinW, kWinH) && sok;
		}
		LOG("stale overlay (stage A): %s", sok ? "PASS" : "FAIL");
		pass = pass && sok;
		output = cur_out;
		if (stale.image != VK_NULL_HANDLE) {
			destroy_image(vk, stale);
		}
		if (big_in.image != VK_NULL_HANDLE) {
			destroy_image(vk, big_in);
		}
		if (big_ov.image != VK_NULL_HANDLE) {
			destroy_image(vk, big_ov);
		}
	}
	if (!do_lift && !do_cursor) {
		destroy_image(vk,
		              output); // --lift / --cursor keep it (their
		                       // fallback sample source) until the end
	}

	// ---- Snap through the service's weave DP (identity on sim_display's
	// default period of 1 — the call must still succeed and return a rect).
	{
		XrRect2Di origin = {{kWinOrigin.x, kWinOrigin.y}, {(int32_t)kWinW, (int32_t)kWinH}};
		XrRect2Di target = {{kWinOrigin.x + 13, kWinOrigin.y + 7}, {(int32_t)kWinW, (int32_t)kWinH}};
		XrRect2Di snapped = {};
		XrResult r = pfn_snap(session, &origin, &target, &snapped);
		bool ok = XR_SUCCEEDED(r) && snapped.extent.width == target.extent.width;
		LOG("snap (%d,%d) -> (%d,%d) result=%d -> %s", target.offset.x, target.offset.y, snapped.offset.x,
		    snapped.offset.y, (int)r, ok ? "OK" : "WRONG");
		pass = pass && ok;
	}

	// ---- Bulk grid snap (spec v11, #1723): the Wayland drag-lattice probe's
	// grid (129 x 129 at 3 px around the drag start, origin (0, 0)) in ONE
	// call, against the same points asked one by one. Every grid answer must
	// equal the per-point answer — identity on sim_display's default period of
	// 1; set SIM_DISPLAY_INTERLACE_PERIOD=8 on the SERVICE for a real lattice.
	// Both are timed: the per-point loop is what a press cost before.
	{
		auto ms_since = [](const struct timespec &a) {
			struct timespec b;
			clock_gettime(CLOCK_MONOTONIC, &b);
			return (double)(b.tv_sec - a.tv_sec) * 1e3 + (double)(b.tv_nsec - a.tv_nsec) / 1e6;
		};
		XrWeaveSnapGridInfoDXR gi = {(XrStructureType)XR_TYPE_WEAVE_SNAP_GRID_INFO_DXR};
		gi.originRect = {{0, 0}, {(int32_t)kWinW, (int32_t)kWinH}};
		gi.firstTarget = {-192, -192};
		gi.step = {3, 3};
		gi.countX = 129;
		gi.countY = 129;

		uint32_t n = 0;
		XrResult r = pfn_grid(session, &gi, 0, &n, nullptr, nullptr);
		bool ok = XR_SUCCEEDED(r) && n == 129u * 129u;
		LOG("grid snap: count query -> %u points, result=%d -> %s", n, (int)r, ok ? "OK" : "WRONG");
		pass = pass && ok;

		std::vector<XrWeaveSnapGridPointDXR> pts(n);
		XrBool32 declined = XR_TRUE;
		struct timespec t0;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		r = pfn_grid(session, &gi, n, &n, pts.data(), &declined);
		const double grid_ms = ms_since(t0);
		ok = XR_SUCCEEDED(r) && declined == XR_FALSE;
		LOG("grid snap: 129x129 in ONE call: %.2f ms, declined=%d, result=%d -> %s", grid_ms, (int)declined,
		    (int)r, ok ? "OK" : "WRONG");
		pass = pass && ok;

		uint32_t identity = 0, mismatch = 0;
		clock_gettime(CLOCK_MONOTONIC, &t0);
		for (uint32_t j = 0; j < 129; j++) {
			for (uint32_t i = 0; i < 129; i++) {
				XrRect2Di o = gi.originRect;
				XrRect2Di t = o;
				t.offset = {gi.firstTarget.x + 3 * (int32_t)i, gi.firstTarget.y + 3 * (int32_t)j};
				XrRect2Di sn = {};
				pfn_snap(session, &o, &t, &sn);
				const XrWeaveSnapGridPointDXR &p = pts[j * 129 + i];
				if (sn.offset.x - t.offset.x != p.dx || sn.offset.y - t.offset.y != p.dy) {
					mismatch++;
				}
				if (p.dx == 0 && p.dy == 0) {
					identity++;
				}
			}
		}
		const double per_point_ms = ms_since(t0);
		ok = mismatch == 0;
		LOG("grid snap: the same 16641 points one call each: %.1f ms (%.1fx the grid call); %u mismatch(es), "
		    "%u identity -> %s",
		    per_point_ms, grid_ms > 0.0 ? per_point_ms / grid_ms : 0.0, mismatch, identity, ok ? "OK" : "WRONG");
		pass = pass && ok;
		if (getenv("SIM_DISPLAY_INTERLACE_PERIOD") == nullptr) {
			ok = identity == 129u * 129u;
			LOG("grid snap: sim_display's default period of 1 is identity everywhere -> %s", ok ? "OK" : "WRONG");
			pass = pass && ok;
		}

		// The largest grid the spec allows, in one call (a dense 1-px table).
		XrWeaveSnapGridInfoDXR big = gi;
		big.firstTarget = {-512, -512};
		big.step = {1, 1};
		big.countX = XR_WEAVE_SNAP_GRID_MAX_AXIS_DXR;
		big.countY = XR_WEAVE_SNAP_GRID_MAX_AXIS_DXR;
		std::vector<XrWeaveSnapGridPointDXR> bigpts(XR_WEAVE_SNAP_GRID_MAX_POINTS_DXR);
		clock_gettime(CLOCK_MONOTONIC, &t0);
		r = pfn_grid(session, &big, (uint32_t)bigpts.size(), &n, bigpts.data(), &declined);
		ok = XR_SUCCEEDED(r) && n == XR_WEAVE_SNAP_GRID_MAX_POINTS_DXR;
		LOG("grid snap: 1024x1024 (the maximum, 2 MB reply) in ONE call: %.1f ms, result=%d -> %s", ms_since(t0),
		    (int)r, ok ? "OK" : "WRONG");
		pass = pass && ok;

		// Rejections: validated in the runtime, the session survives them.
		XrWeaveSnapGridInfoDXR bad = gi;
		bad.countX = XR_WEAVE_SNAP_GRID_MAX_AXIS_DXR + 1;
		r = pfn_grid(session, &bad, 0, &n, nullptr, nullptr);
		ok = r == XR_ERROR_VALIDATION_FAILURE;
		bad = gi;
		bad.step = {0, 3};
		r = pfn_grid(session, &bad, 0, &n, nullptr, nullptr);
		ok = ok && r == XR_ERROR_VALIDATION_FAILURE;
		r = pfn_grid(session, &gi, 10, &n, pts.data(), &declined);
		ok = ok && r == XR_ERROR_SIZE_INSUFFICIENT;
		r = pfn_grid(session, &gi, (uint32_t)pts.size(), &n, pts.data(), &declined);
		ok = ok && XR_SUCCEEDED(r);
		LOG("grid snap: oversize axis / zero step / short buffer rejected, next call fine -> %s", ok ? "OK" : "WRONG");
		pass = pass && ok;
	}

	// ---- Server-side Kooima for the weave window (#1699): a locate chaining
	// XrViewDisplayRawDXR goes to the service (session_locate_views_rig ->
	// ipc_try_get_oop_view_poses), which now sources the canvas from the bound
	// weave geometry (multi_compositor_get_window_metrics). The raw canvas must
	// be the bound window: 1280x720 px, at the pixel pitch of the panel the
	// runtime reports (XR_DXR_display_info), never a constant: sim_display's
	// default is 0.344 m / 1920 px, but it adopts the box's real panel.
	if (has_rig) {
		XrReferenceSpaceCreateInfo rsci = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
		rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
		rsci.poseInReferenceSpace.orientation.w = 1.0f;
		XrSpace local = XR_NULL_HANDLE;
		XR_CHECK(xrCreateReferenceSpace(session, &rsci, &local));
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		XrViewLocateInfo vli = {XR_TYPE_VIEW_LOCATE_INFO};
		vli.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
		vli.displayTime = (XrTime)ts.tv_sec * 1000000000LL + ts.tv_nsec;
		vli.space = local;
		XrViewDisplayRawDXR raw = {(XrStructureType)XR_TYPE_VIEW_DISPLAY_RAW_DXR};
		XrViewState vs = {XR_TYPE_VIEW_STATE};
		vs.next = &raw;
		XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
		uint32_t n = 0;
		XrResult r = xrLocateViews(session, &vli, &vs, 2, &n, views);
		bool ok = XR_SUCCEEDED(r) && n == 2;
		for (uint32_t i = 0; ok && i < n; i++) {
			LOG("locate view %u: pos (%.3f,%.3f,%.3f) fov L=%.1f R=%.1f U=%.1f D=%.1f deg", i,
			    (double)views[i].pose.position.x, (double)views[i].pose.position.y,
			    (double)views[i].pose.position.z, (double)views[i].fov.angleLeft * 57.2958,
			    (double)views[i].fov.angleRight * 57.2958, (double)views[i].fov.angleUp * 57.2958,
			    (double)views[i].fov.angleDown * 57.2958);
		}
		const bool px_ok = raw.canvasRectPx.extent.width == (int32_t)kWinW &&
		                   raw.canvasRectPx.extent.height == (int32_t)kWinH;
		bool canvas_ok = px_ok;
		if (panel_pitch_m > 0.0) {
			const double want_w_m = (double)kWinW * panel_pitch_m, want_h_m = (double)kWinH * panel_pitch_m;
			canvas_ok = px_ok && raw.canvasSizeMeters.width > want_w_m * 0.98 &&
			            raw.canvasSizeMeters.width < want_w_m * 1.02 &&
			            raw.canvasSizeMeters.height > want_h_m * 0.98 &&
			            raw.canvasSizeMeters.height < want_h_m * 1.02;
			LOG("locate raw: canvas (%d,%d %dx%d)px %.4fx%.4fm eyes=%u tracking=%d (want %ux%u px, %.4fx%.4fm "
			    "at the reported panel's %.4f mm pitch) -> %s",
			    raw.canvasRectPx.offset.x, raw.canvasRectPx.offset.y, raw.canvasRectPx.extent.width,
			    raw.canvasRectPx.extent.height, (double)raw.canvasSizeMeters.width,
			    (double)raw.canvasSizeMeters.height, raw.eyeCountOutput, (int)raw.isTracking, kWinW, kWinH,
			    want_w_m, want_h_m, panel_pitch_m * 1000.0, canvas_ok ? "OK (per-window canvas)" : "WRONG");
		} else {
			// No panel size to compare with (XR_DXR_display_info absent, or a
			// panel of unknown physical size): the pixels are still checked.
			LOG("locate raw: canvas (%d,%d %dx%d)px %.4fx%.4fm eyes=%u tracking=%d (want %ux%u px; metres "
			    "NOT checked, the runtime reports no panel size) -> %s",
			    raw.canvasRectPx.offset.x, raw.canvasRectPx.offset.y, raw.canvasRectPx.extent.width,
			    raw.canvasRectPx.extent.height, (double)raw.canvasSizeMeters.width,
			    (double)raw.canvasSizeMeters.height, raw.eyeCountOutput, (int)raw.isTracking, kWinW, kWinH,
			    px_ok ? "OK (pixels only)" : "WRONG");
		}
		LOG("xrLocateViews -> %d (%u views)", (int)r, n);
		pass = pass && ok && canvas_ok;
		xrDestroySpace(local);
	} else {
		LOG("XR_DXR_view_rig not offered — server-side Kooima check skipped");
	}

	// ---- Spec-v6 N-view atlas (#774): 2x1 red|cyan, packed == input (stage A
	// supports the zero-copy case) -> one content view, anaglyph WHITE.
	{
		const uint32_t cvw = 640, cvh = 360;
		std::vector<uint8_t> nv_px((size_t)2 * cvw * cvh * 4);
		for (uint32_t y = 0; y < cvh; y++) {
			for (uint32_t x = 0; x < cvw; x++) {
				put_px(nv_px, 2 * cvw, (int)x, (int)y, 0xFF, 0x00, 0x00);         // tile0 left = RED
				put_px(nv_px, 2 * cvw, (int)(cvw + x), (int)y, 0x00, 0xFF, 0xFF); // tile1 right = CYAN
			}
		}
		Image nv_input;
		bool v6ok = create_exported_image(vk, 2 * cvw, cvh, nv_input) && upload_and_release(vk, nv_input, nv_px);
		XrWeaveSubmitLayoutDXR lay = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_LAYOUT_DXR};
		lay.viewCount = 2;
		lay.tileColumns = 2;
		lay.tileRows = 1;
		lay.contentViewWidth = cvw;
		lay.contentViewHeight = cvh;
		XrWeaveSubmitInfoDXR v6submit = {(XrStructureType)XR_TYPE_WEAVE_SUBMIT_INFO_DXR};
		v6submit.next = &lay;
		v6submit.inputTexture = (void *)(intptr_t)nv_input.fd;
		v6submit.firstChunk = XR_TRUE;
		int v6fd = -1;
		uint32_t v6w = 0, v6h = 0;
		for (int frame = 0; v6ok && frame < 3; frame++) {
			XrWeaveOutputDXR out = {(XrStructureType)XR_TYPE_WEAVE_OUTPUT_DXR};
			XrResult r = pfn_submit(session, &v6submit, &out);
			if (XR_FAILED(r)) {
				LOG("v6 FAIL: xrWeaveSubmitDXR frame %d -> %d", frame, (int)r);
				v6ok = false;
				break;
			}
			if (out.weavedTexture != nullptr && v6fd < 0) {
				v6fd = (int)(intptr_t)out.weavedTexture;
			}
			v6w = out.width;
			v6h = out.height;
		}
		if (v6ok && (v6fd < 0 || v6w != cvw || v6h != cvh)) {
			LOG("v6 FAIL: output fd=%d dims %ux%u (want %ux%u)", v6fd, v6w, v6h, cvw, cvh);
			v6ok = false;
		}
		Image v6out;
		if (v6ok && import_output_image(vk, v6fd, v6w, v6h, v6out)) {
			v6fd = -1;
			std::vector<uint8_t> v6px;
			if (readback(vk, v6out, v6px)) {
				dump_ppm(v6px, v6w, v6h, dump_dir + "/weave_probe_linux_v6_output.ppm");
				uint8_t r, g, b, a;
				sample(v6px, v6w, (int)cvw / 2, (int)cvh / 2, &r, &g, &b, &a);
				bool white = (r > 150 && g > 150 && b > 150);
				LOG("v6 centre @(%u,%u) = (%u,%u,%u) want white -> %s", cvw / 2, cvh / 2, r, g, b,
				    white ? "OK" : "WRONG");
				v6ok = white;
			} else {
				v6ok = false;
			}
			destroy_image(vk, v6out);
		} else if (v6ok) {
			LOG("v6 FAIL: could not import the v6 output");
			v6ok = false;
		}
		if (v6fd >= 0) {
			close(v6fd);
		}
		LOG("v6 N-view atlas: %s", v6ok ? "PASS" : "FAIL");
		pass = pass && v6ok;
		destroy_image(vk, nv_input);
	}

	if (do_lift) {
		const bool lift_ok =
		    run_lift(vk, instance, session, pfn_bind2, pfn_submit, panel, output, lift_log, dump_dir);
		pass = pass && lift_ok;
		destroy_image(vk, output);
	}

	if (do_cursor) {
		const bool cursor_ok = run_cursor(vk, session, pfn_submit, output, dump_dir, cursor_dmabuf);
		pass = pass && cursor_ok;
		destroy_image(vk, output);
	}

	xrDestroySession(session);
	xrDestroyInstance(instance);
	destroy_image(vk, input[0]);
	destroy_image(vk, input[1]);
	destroy_image(vk, overlay);
	vkDestroyFence(vk.device, vk.fence, nullptr);
	vkDestroyCommandPool(vk.device, vk.pool, nullptr);
	vkDestroyDevice(vk.device, nullptr);
	vkDestroyInstance(vk.instance, nullptr);

	LOG("%s", pass ? "PASS" : "FAIL");
	return pass ? 0 : 1;
}
