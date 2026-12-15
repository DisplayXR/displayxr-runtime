// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  SR Cube OpenXR Ext VK - OpenXR with XR_DXR_win32_window_binding (Vulkan)
 *
 * Vulkan port of cube_handle_d3d11. Projection layer only, no HUD/quad layer.
 */

#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <windows.h>

#include "dxr_view_config.h"
#include "input_handler.h"
#include "logging.h"
#include "projection_depth.h"
#include "vk_renderer.h"
#include "xr_session.h"

#include "hud_renderer.h"
#include "text_overlay.h"
#include "tracking_loss_director.h" // MANUAL eye-tracking demo (T + L)
#include "dxr_mode_tracking.h" // does the ACTIVE rendering mode track the viewer?
#include "atlas_capture.h"
#include "weave_pattern_test.h" // tools/weave_qa: side-by-side test patterns, one half per view

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace DirectX;

// ============================================================================
// Stylus mode (ADR-034 Amendment 8) — optional, `--stylus` / DXR_STYLUS=1.
//
// Binds /interaction_profiles/logitech/mx_ink_stylus_logitech
// (XR_LOGITECH_mx_ink_stylus_interaction) on both hands through the shared
// test_apps/common/dxr_stylus.h and draws, for the hand that holds the pen,
// the tip marker (grows with tip force), the barrel and the aim ray with the
// textured cube, plus a three-axis jack at the tip and the ray as lines in the
// pressure colour (green = hovering, through yellow to red at full pressure,
// blue = docked). A rising edge of the front cluster click buzzes that hand.
// Drive it with the sim-stylus provider (DXR_INPUT_SIM_STYLUS_ENABLE=1) or
// any stylus input provider.
// ============================================================================

static bool g_stylusMode = false;
static dxr::Stylus g_stylus;
static dxr::StylusDraws g_stylusDraws;

static void StylusLogToApp(bool error, const char *msg)
{
    if (error) {
        LOG_ERROR("%s", msg);
    } else {
        LOG_INFO("%s", msg);
    }
}

static const char* APP_NAME = "cube_handle_vk_win";

static const wchar_t* WINDOW_CLASS = L"SRCubeOpenXRExtVKClass";
static const wchar_t* WINDOW_TITLE = L"Vulkan Cube \u2014 VK Native Compositor (External Window)";

// HUD overlay fractions: WIDTH_FRACTION anchors how wide the HUD appears on screen;
// HEIGHT_FRACTION sets the HUD texture pixel height (aspect ratio preserved dynamically).
static const float HUD_WIDTH_FRACTION = 0.30f;
static const float HUD_HEIGHT_FRACTION = 0.50f;
static const float CAMERA_HALF_TAN_VFOV = 0.32491969623f; // tan(18°) → 36° vFOV

// Global state (shared between main thread and render thread)
// Cube test apps start with the WSUI HUD hidden — it skews perf comparisons
// against HUD-less apps (avatar, Unity). Shift+Tab shows it when wanted.
static InputState g_inputState = [] { InputState s; s.hudVisible = false; return s; }();
static std::mutex g_inputMutex;
static std::atomic<bool> g_running{true};
static XrSessionManager* g_xr = nullptr;

// #542 'H' (validation affordance): toggle the HARDWARE display state alone
// for the current mode via xrRequestDisplayModeDXR — the mode, the app's
// content, and the DP's weave/blit processing are untouched. In 3D the panel
// shows the woven atlas flat (blurry); fading parallax to zero converges
// back to sharp — the MANUAL tracking-loss transition shape (#522). The
// runtime auto-clears the override on the next mode request, so the local
// note resets whenever the mode changes. Toggle flag is atomic (set on the
// message-pump thread, consumed on the render thread).
static std::atomic<bool> g_hwToggleRequested{false};
// MANUAL eye-tracking demo (tracking_loss_director.h): L cycles the app's
// tracker-loss preset (converge / lens-2D / off); P is parallax here. The
// director itself lives on the render thread.
static std::atomic<bool> g_lossPresetCycleRequested{false};
static dxr_demo::TrackingLossDirector g_lossDirector;
static dxr_demo::ModeTrackingWatch g_modeTracking; // the active mode's hasTracking
static bool g_hwOverrideActive = false;       // render-thread only
static bool g_hwOverride3D = false;           // render-thread only
static uint32_t g_hwOverrideModeIndex = 0;    // render-thread only

// Set DISPLAYXR_TRANSPARENT_BG=1 in the environment to opt into transparent
// desktop composition: the HWND is created with WS_EX_NOREDIRECTIONBITMAP +
// null background brush, the cube clears RGBA(0,0,0,0), and the win32 window
// binding asks the runtime to chroma-key the woven output back to alpha.
// Pairs with PR #3c (Leia VK chroma-key DP).
static bool TransparentBackgroundEnabled() {
    static const bool e = []() {
        const char *v = getenv("DISPLAYXR_TRANSPARENT_BG");
        return v != nullptr && *v != '\0' && *v != '0';
    }();
    return e;
}

// Vulkan handles needed for the 'I'-key atlas readback (single-writer in
// main() before the render thread launches; render thread only reads).
static VkPhysicalDevice                            g_vkPhysDevice = VK_NULL_HANDLE;
static const std::vector<XrSwapchainImageVulkanKHR>* g_vkSwapchainImages = nullptr;
static VkFormat                                    g_vkColorFormat = VK_FORMAT_UNDEFINED;
static UINT g_windowWidth = 1280;
static UINT g_windowHeight = 720;

// Fullscreen state
static bool g_fullscreen = false;
// weave QA pattern mode: fullscreen always goes to the 3D panel (its desktop position from
// xrGetSystemProperties), not to whichever monitor the window happened to open on.
static bool g_fullscreenOnPanel = false;
static uint32_t g_panelPxW = 0, g_panelPxH = 0;   // the 3D panel's native mode (display info)

// The 3D panel's monitor. One monitor at the panel's native resolution: that one (the runtime's
// desktop position can name the wrong monitor when a second screen is on; seen with runtime
// v2.59.1: the laptop's origin). None or several (a 4K laptop next to a 4K panel): the monitor
// at the runtime's desktop position, preferring one of the resolution matches. The primary
// monitor only as a last resort (review on #2906: it put the pattern on the laptop).
static HMONITOR FindPanelMonitor()
{
    struct Ctx { HMONITOR hits[16]; int n; } ctx = {{}, 0};
    if (g_panelPxW && g_panelPxH) {
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR m, HDC, LPRECT, LPARAM lp) -> BOOL {
            Ctx* c = (Ctx*)lp;
            MONITORINFOEXW mi = {};
            mi.cbSize = sizeof(mi);
            DEVMODEW dm = {};
            dm.dmSize = sizeof(dm);
            if (GetMonitorInfoW(m, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
                dm.dmPelsWidth == g_panelPxW && dm.dmPelsHeight == g_panelPxH && c->n < 16) {
                c->hits[c->n++] = m;
            }
            return TRUE;
        }, (LPARAM)&ctx);
    }
    if (ctx.n == 1) return ctx.hits[0];
    POINT at = {(LONG)g_displayScreenLeft, (LONG)g_displayScreenTop};
    HMONITOR there = MonitorFromPoint(at, MONITOR_DEFAULTTONULL);
    if (there) {
        if (ctx.n == 0) return there;
        for (int i = 0; i < ctx.n; i++)
            if (ctx.hits[i] == there) return there;
    }
    if (ctx.n > 1) return ctx.hits[0];
    POINT origin = {0, 0};
    return MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
}
static RECT g_savedWindowRect = {};
static DWORD g_savedWindowStyle = 0;

// tools/weave_qa (DISPLAYXR_WEAVE_PATTERN): side-by-side test images, the left half in
// view 0 and the right half in view 1, full screen, with no cube or HUD, so a stereo camera
// in front of the panel can measure the weave (test_apps/common/weave_pattern_test.h).
static dxr_test::WeavePattern g_weavePattern;

// Copies the pattern into every view's rect (UploadViews: a staging-buffer copy, in place of
// RenderScene). False = not drawn (unsupported format), and the caller draws the cube.
static bool WeavePatternUploadViews(VkRenderer& r, uint32_t imageIndex, VkFormat fmt,
                                    const EyeRenderParams* eyes, int eyeCount)
{
    bool bgra;
    switch (fmt) {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB: bgra = true; break;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB: bgra = false; break;
    default: {
        static bool warned = false;
        if (!warned) {
            warned = true;
            LOG_ERROR("weave pattern: swapchain format %d is not 8-bit RGBA/BGRA - cannot show the pattern", (int)fmt);
        }
        return false;
    }
    }
    if (eyeCount <= 0 || eyeCount > 8) return false;
    static int logged = -1;
    const int shown = g_weavePattern.latch(0); // one image per frame for every view
    if (shown != logged) {
        logged = shown;
        LOG_INFO("weave pattern: showing %s in %ux%u per view (format %d)",
                 g_weavePattern.images[shown].path.c_str(), eyes[0].width, eyes[0].height, (int)fmt);
    }
    ViewUpload up[8];
    for (int eye = 0; eye < eyeCount; eye++) {
        const EyeRenderParams& e = eyes[eye];
        if (e.width == 0 || e.height == 0) return false;
        const int half = eye <= 0 ? 0 : 1;
        const std::vector<uint8_t>& px = g_weavePattern.view(eye, e.width, e.height, bgra);
        // Id from the image view() resampled: the frame's latched one.
        up[eye] = {e.viewportX, e.viewportY, e.width, e.height, 0, px.data(),
                   g_weavePattern.cache[half].image * 2 + half};
    }
    return UploadViews(r, imageIndex, up, eyeCount);
}

// #439 Phase 3 — handle + mask + Local2D layer modes (§8 cases 2/3/4), VK leg.
// DXR_LOCAL2D_PANEL=1  — submit a Local2D panel layer (layer-only, IMPLICIT
//                        mask from the panel rect, zero mask calls).
// DXR_LOCAL2D_MASK=1   — additionally create + submit an explicit Tier-2 mask
//                        with 3D island rects (islands weave, panel crisp,
//                        desktop visible where neither covers).
// DXR_LOCAL2D_PANEL2=1 — additionally submit a second, overlapping panel with
//                        XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT.
static bool g_l2dPanel = false;
static bool g_l2dMask = false;
// #2342: DXR_LOCAL2D_MASK=3 additionally acquires the Tier-3 render target and
// draws one app-authored stroke into it (a 3D bar down the left edge, outside
// both rect islands) — the authored mask that has to reach the compositor as a
// PLANE, mirroring cube_handle_d3d11_win's #918 review F1 mode.
static bool g_l2dMaskTier3 = false;
static bool g_l2dPanel2 = false;

/*!
 * #2342: the Tier-3 stroke, Vulkan flavour
 * (XrLocal3DZoneRenderTargetVulkanDXR). The runtime hands the R8 image in
 * COLOR_ATTACHMENT_OPTIMAL (it is not a transfer destination), so the stroke is
 * a one-attachment render pass that LOADs the existing mask and
 * vkCmdClearAttachments a bar to M=1. Same-queue order is the contract; one-off
 * at activation (submitImmediate).
 */
static void DrawTier3StrokeVk(VkRenderer *renderer) {
  if (g_zone.pfnAcquire == nullptr) {
    LOG_ERROR("[mask] Tier-3 requested but xrAcquireLocal3DZoneRenderTargetDXR "
              "is unavailable");
    return;
  }
  XrLocal3DZoneRenderTargetVulkanDXR rtb = {
      (XrStructureType)XR_TYPE_LOCAL_3D_ZONE_RENDER_TARGET_VULKAN_DXR};
  XrResult ar = g_zone.pfnAcquire(g_zone.mask, (void *)&rtb);
  if (XR_FAILED(ar) || rtb.imageView == nullptr) {
    LOG_ERROR("[mask] xrAcquireLocal3DZoneRenderTargetDXR failed (0x%x)",
              (unsigned)ar);
    return;
  }
  VkAttachmentDescription ad = {};
  ad.format = VK_FORMAT_R8_UNORM;
  ad.samples = VK_SAMPLE_COUNT_1_BIT;
  ad.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
  ad.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
  ad.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
  ad.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
  ad.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  ad.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  VkAttachmentReference ar0 = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
  VkSubpassDescription sp = {};
  sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
  sp.colorAttachmentCount = 1;
  sp.pColorAttachments = &ar0;
  VkRenderPassCreateInfo rpci = {VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
  rpci.attachmentCount = 1;
  rpci.pAttachments = &ad;
  rpci.subpassCount = 1;
  rpci.pSubpasses = &sp;
  VkRenderPass rp = VK_NULL_HANDLE;
  VkFramebuffer fb = VK_NULL_HANDLE;
  VkImageView view = (VkImageView)rtb.imageView;
  if (vkCreateRenderPass(renderer->device, &rpci, nullptr, &rp) != VK_SUCCESS) {
    LOG_ERROR("[mask] Tier-3 stroke: render pass create failed");
    return;
  }
  VkFramebufferCreateInfo fci = {VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
  fci.renderPass = rp;
  fci.attachmentCount = 1;
  fci.pAttachments = &view;
  fci.width = rtb.width;
  fci.height = rtb.height;
  fci.layers = 1;
  if (vkCreateFramebuffer(renderer->device, &fci, nullptr, &fb) != VK_SUCCESS) {
    vkDestroyRenderPass(renderer->device, rp, nullptr);
    LOG_ERROR("[mask] Tier-3 stroke: framebuffer create failed");
    return;
  }
  const VkRect2D bar = {
      {(int32_t)(rtb.width / 16), (int32_t)(rtb.height / 3)},
      {rtb.width / 8 - rtb.width / 16, rtb.height * 2 / 3 - rtb.height / 3}};
  renderer->ring.submitImmediate([&](VkCommandBuffer cmd) {
    VkRenderPassBeginInfo rbi = {VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    rbi.renderPass = rp;
    rbi.framebuffer = fb;
    rbi.renderArea = {{0, 0}, {rtb.width, rtb.height}};
    vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    VkClearAttachment ca = {};
    ca.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ca.colorAttachment = 0;
    ca.clearValue.color.float32[0] = 1.0f;
    VkClearRect cr = {bar, 0, 1};
    vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
    vkCmdEndRenderPass(cmd);
  });
  vkDestroyFramebuffer(renderer->device, fb, nullptr);
  vkDestroyRenderPass(renderer->device, rp, nullptr);
  LOG_INFO("[mask] Tier-3 stroke drawn into the %ux%u authored mask (bar %d,%d "
           "%ux%u)",
           rtb.width, rtb.height, bar.offset.x, bar.offset.y, bar.extent.width,
           bar.extent.height);
}
// #491 part 3 — a Local2D backdrop submitted BEFORE the projection (an UNDER
// layer). 0 = off, 2 = opaque checker, 3 = semi-transparent (desktop shows
// through). DXR_LOCAL2D_BACKDROP=1 ⟹ opaque (2); =2 ⟹ semi-transparent (3).
static int g_l2dBackdropVariant = 0;
static bool g_l2dActive = false; // set once panels (+ optional mask) are live
static long g_l2dFrameCounter = 0;
// DXR_LOCAL2D_ACTIVATION_FRAME=N overrides (#2317 P2a: a mid-session move of
// the hub off DIRECT ingress, after N projection-only frames).
static long g_l2dActivationFrame = 10;

// A window-anchored Local2D panel swapchain (static content: filled once, then
// referenced every frame). The image rests in SHADER_READ_ONLY_OPTIMAL so the
// compositor's flatten samples it directly with no per-frame transition.
struct L2DPanel {
    XrSwapchain swapchain = XR_NULL_HANDLE;
    uint32_t imageIndex = 0;
    uint32_t w = 0, h = 0;
};
static L2DPanel g_panel1, g_panel2, g_backdrop;
static XrRect2Di g_panel1Rect, g_panel2Rect, g_backdropRect;

// XR_DXR_view_rig (#396 W7 dogfood): the app chains a rig descriptor
// (XrDisplayRigDXR, or XrCameraRigDXR in camera mode) on every xrLocateViews
// and consumes the runtime's render-ready XrView{pose, fov} directly — the
// per-frame Kooima generation is deleted; only clip policy stays app-side.
// Per-view staging container (matrices column-major):
struct RigView {
    float view_matrix[16];
    float projection_matrix[16];
    XrFovf fov;
};

// Column-major view matrix from a render-ready XrView pose:
// viewMatrix = R^T * translate(-position) — same construction as the
// displayxr::math rigs.
static void ViewMatrixFromXrPose(const XrPosef& pose, float* out) {
    const float qx = pose.orientation.x, qy = pose.orientation.y;
    const float qz = pose.orientation.z, qw = pose.orientation.w;
    float rot[16] = {};
    rot[0] = 1.0f - 2.0f * (qy * qy + qz * qz);
    rot[1] = 2.0f * (qx * qy + qz * qw);
    rot[2] = 2.0f * (qx * qz - qy * qw);
    rot[4] = 2.0f * (qx * qy - qz * qw);
    rot[5] = 1.0f - 2.0f * (qx * qx + qz * qz);
    rot[6] = 2.0f * (qy * qz + qx * qw);
    rot[8] = 2.0f * (qx * qz + qy * qw);
    rot[9] = 2.0f * (qy * qz - qx * qw);
    rot[10] = 1.0f - 2.0f * (qx * qx + qy * qy);
    rot[15] = 1.0f;
    for (int i = 0; i < 16; i++) out[i] = 0.0f;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            out[j * 4 + i] = rot[i * 4 + j]; // R^T
    out[15] = 1.0f;
    out[12] = -(out[0] * pose.position.x + out[4] * pose.position.y + out[8] * pose.position.z);
    out[13] = -(out[1] * pose.position.x + out[5] * pose.position.y + out[9] * pose.position.z);
    out[14] = -(out[2] * pose.position.x + out[6] * pose.position.y + out[10] * pose.position.z);
}

// Column-major GL ([-1,1] clip-z) off-axis projection from a render-ready
// XrView fov + the app's own clip policy (fov is clip-independent). Pair with
// convert_projection_gl_to_zero_to_one() for Vulkan.
static void ProjectionFromXrFov(const XrFovf& fov, float nearZ, float farZ, float* out) {
    const float l = tanf(fov.angleLeft) * nearZ;
    const float r = tanf(fov.angleRight) * nearZ;
    const float b = tanf(fov.angleDown) * nearZ;
    const float t = tanf(fov.angleUp) * nearZ;
    for (int i = 0; i < 16; i++) out[i] = 0.0f;
    out[0] = 2.0f * nearZ / (r - l);
    out[5] = 2.0f * nearZ / (t - b);
    out[8] = (r + l) / (r - l);
    out[9] = (t + b) / (t - b);
    out[10] = -(farZ + nearZ) / (farZ - nearZ);
    out[11] = -1.0f;
    out[14] = -2.0f * farZ * nearZ / (farZ - nearZ);
}

// Display-local eye distance for the ZDP-anchored clip: z of (rigPose^-1 *
// eyeWorld). Degenerates to pose.position.z at identity rig pose.
static float RigLocalEyeZ(const XrPosef& rig, const XrVector3f& eyeWorld) {
    const float dx = eyeWorld.x - rig.position.x;
    const float dy = eyeWorld.y - rig.position.y;
    const float dz = eyeWorld.z - rig.position.z;
    const float qx = -rig.orientation.x, qy = -rig.orientation.y;
    const float qz = -rig.orientation.z, qw = rig.orientation.w;
    const float cx = qy * dz - qz * dy + qw * dx;
    const float cy = qz * dx - qx * dz + qw * dy;
    return dz + 2.0f * (qx * cy - qy * cx);
}

// Toggle fullscreen mode for the app window
static void ToggleFullscreen(HWND hwnd) {
    if (g_fullscreen) {
        // Exit fullscreen - restore window style and position
        SetWindowLong(hwnd, GWL_STYLE, g_savedWindowStyle);
        SetWindowPos(hwnd, HWND_TOP,
            g_savedWindowRect.left, g_savedWindowRect.top,
            g_savedWindowRect.right - g_savedWindowRect.left,
            g_savedWindowRect.bottom - g_savedWindowRect.top,
            SWP_FRAMECHANGED);
        g_fullscreen = false;
        LOG_INFO("Exited fullscreen mode");
    } else {
        // Enter fullscreen - save state and go borderless
        g_savedWindowStyle = GetWindowLong(hwnd, GWL_STYLE);
        GetWindowRect(hwnd, &g_savedWindowRect);

        HMONITOR hMonitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        if (g_fullscreenOnPanel) hMonitor = FindPanelMonitor();
        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfo(hMonitor, &mi);

        SetWindowLong(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(hwnd, HWND_TOP,
            mi.rcMonitor.left, mi.rcMonitor.top,
            mi.rcMonitor.right - mi.rcMonitor.left,
            mi.rcMonitor.bottom - mi.rcMonitor.top,
            SWP_FRAMECHANGED);
        g_fullscreen = true;
        LOG_INFO("Entered fullscreen mode");
    }
}

LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    {
        std::lock_guard<std::mutex> lock(g_inputMutex);
        UpdateInputState(g_inputState, msg, wParam, lParam);
    }

    switch (msg) {
    case WM_LBUTTONDOWN:
        SetCapture(hwnd);  // Outside mutex — safe from reentrant deadlock
        return 0;

    case WM_LBUTTONUP:
        ReleaseCapture();  // Outside mutex — WM_CAPTURECHANGED can safely re-enter
        return 0;

    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            g_windowWidth = LOWORD(lParam);
            g_windowHeight = HIWORD(lParam);
        }
        return 0;

    case WM_CLOSE:
        // Graceful shutdown: ask OpenXR to end the session so the state machine
        // runs STOPPING -> xrEndSession -> EXITING -> exitRequested before cleanup.
        if (g_xr && g_xr->session != XR_NULL_HANDLE && g_xr->sessionRunning) {
            xrRequestExitSession(g_xr->session);
            return 0;
        }
        g_running.store(false);
        PostQuitMessage(0);
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            PostMessage(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        if (wParam == VK_F11) {
            if (!g_fullscreenOnPanel) ToggleFullscreen(hwnd);   // weave QA stays fullscreen
            return 0;
        }
        // #542: 'H' toggles the HARDWARE display state alone for the current
        // mode (xrRequestDisplayModeDXR) — handled on the render thread.
        if (wParam == 'H') {
            g_hwToggleRequested.store(true);
            return 0;
        }
        if (wParam == 'L') {
            g_lossPresetCycleRequested.store(true);
            return 0;
        }
        break;

    case WM_TIMER:
        if (wParam == dxr_capture::kFlashTimerId) {
            dxr_capture::TickCaptureFlash(hwnd);
            return 0;
        }
        break;

    case dxr_capture::kFlashUserMsg:
        dxr_capture::TriggerCaptureFlash(hwnd);
        return 0;
    }

    return DefWindowProc(hwnd, msg, wParam, lParam);
}

static HWND CreateAppWindow(HINSTANCE hInstance, int width, int height) {
    LOG_INFO("Creating application window (%dx%d)", width, height);

    const bool transparent = TransparentBackgroundEnabled();

    WNDCLASSEX wc = {};
    wc.cbSize = sizeof(WNDCLASSEX);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    // For transparent backgrounds the HWND must NOT have a redirection bitmap
    // and must NOT have a background brush — DComp's per-pixel alpha-out
    // composes through to the desktop only when both are absent. See
    // docs/specs/extensions/XR_DXR_win32_window_binding.md "Transparent-window contract".
    wc.hbrBackground = transparent ? nullptr : (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = WINDOW_CLASS;

    if (!RegisterClassEx(&wc)) {
        DWORD err = GetLastError();
        if (err != ERROR_CLASS_ALREADY_EXISTS) {
            LOG_ERROR("Failed to register window class, error: %lu", err);
            return nullptr;
        }
    }

    RECT rect = { 0, 0, width, height };
    AdjustWindowRect(&rect, WS_OVERLAPPEDWINDOW, FALSE);

    DWORD exStyle = transparent ? WS_EX_NOREDIRECTIONBITMAP : 0;
    HWND hwnd = CreateWindowEx(exStyle, WINDOW_CLASS, WINDOW_TITLE, WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT,
        rect.right - rect.left, rect.bottom - rect.top,
        nullptr, nullptr, hInstance, nullptr);

    if (!hwnd) {
        LOG_ERROR("Failed to create window, error: %lu", GetLastError());
        return nullptr;
    }

    LOG_INFO("Window created: 0x%p", hwnd);
    return hwnd;
}

struct PerformanceStats {
    std::chrono::high_resolution_clock::time_point lastTime;
    float deltaTime = 0.0f;
    float fps = 0.0f;
    float frameTimeMs = 0.0f;
    int frameCount = 0;
    float fpsAccumulator = 0.0f;
};

static void UpdatePerformanceStats(PerformanceStats& stats) {
    auto now = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::microseconds>(now - stats.lastTime);
    stats.deltaTime = duration.count() / 1000000.0f;
    stats.frameTimeMs = duration.count() / 1000.0f;
    stats.lastTime = now;
    stats.fpsAccumulator += stats.deltaTime;
    stats.frameCount++;
    if (stats.fpsAccumulator >= 1.0f) {
        stats.fps = stats.frameCount / stats.fpsAccumulator;
        stats.frameCount = 0;
        stats.fpsAccumulator = 0.0f;
    }
}

// #439 Phase 3 — create a window-anchored Local2D panel swapchain and fill it
// once (static content). Mirrors the D3D11 leg's CreateAndFillL2DPanel: same two
// content variants (0 = opaque checker core + half-transparent green premul
// border; 1 = opaque white stripes + UNPREMULTIPLIED orange a=128). Fills via a
// host-visible staging buffer + vkCmdCopyBufferToImage, then leaves the image in
// SHADER_READ_ONLY_OPTIMAL so the compositor flatten samples it directly.
static uint32_t FindMemoryTypeIdx(VkPhysicalDevice phys, uint32_t typeBits, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        if ((typeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & props) == props) {
            return i;
        }
    }
    return UINT32_MAX;
}

// Prefer the _SRGB format for Local2D panels when the session advertises it
// (ADR-044 / INV-4.6): the CPU-authored bytes are display-referred, so a
// UNORM declaration would have a format-honest compositor encode them twice.
static int64_t PickPanelFormat(XrSession session, int64_t srgb, int64_t unorm) {
    // A/B knob, same switch as displayxr-common's swapchains (#1795).
    const char* enc = getenv("DXR_SWAPCHAIN_ENCODING");
    if (enc != nullptr && strcmp(enc, "unorm") == 0) return unorm;
    uint32_t n = 0;
    xrEnumerateSwapchainFormats(session, 0, &n, nullptr);
    std::vector<int64_t> formats(n);
    if (n > 0) {
        xrEnumerateSwapchainFormats(session, n, &n, formats.data());
    }
    for (int64_t f : formats) {
        if (f == srgb) return f;
    }
    return unorm;
}

static bool CreateAndFillL2DPanel(XrSessionManager& xr, VkRenderer* renderer,
                                  uint32_t w, uint32_t h, int variant, L2DPanel& out) {
    if (w == 0 || h == 0) {
        return false;
    }
    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                     XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    sci.format = PickPanelFormat(xr.session, (int64_t)VK_FORMAT_B8G8R8A8_SRGB, (int64_t)VK_FORMAT_B8G8R8A8_UNORM);
    sci.sampleCount = 1;
    sci.width = w;
    sci.height = h;
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(xr.session, &sci, &out.swapchain))) {
        LOG_ERROR("Local2D panel: xrCreateSwapchain failed");
        return false;
    }
    out.w = w;
    out.h = h;

    uint32_t n = 0;
    xrEnumerateSwapchainImages(out.swapchain, 0, &n, nullptr);
    std::vector<XrSwapchainImageVulkanKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    if (n == 0 || XR_FAILED(xrEnumerateSwapchainImages(out.swapchain, n, &n,
                                                       (XrSwapchainImageBaseHeader*)imgs.data()))) {
        LOG_ERROR("Local2D panel: xrEnumerateSwapchainImages failed");
        return false;
    }

    XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t idx = 0;
    if (XR_FAILED(xrAcquireSwapchainImage(out.swapchain, &ai, &idx))) {
        return false;
    }
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(out.swapchain, &wi);
    out.imageIndex = idx;
    VkImage img = imgs[idx].image;

    // CPU-build the BGRA8 content (identical bytes to the D3D11 leg).
    size_t stride = (size_t)w * 4;
    std::vector<uint8_t> buf(stride * h);
    const uint32_t border = 24;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t* row = buf.data() + (size_t)y * stride;
        for (uint32_t x = 0; x < w; x++) {
            uint8_t* px = row + (size_t)x * 4; // B,G,R,A
            if (variant == 2) {
                // #491 part 3 backdrop (opaque): coarse cyan/blue checker — an
                // obvious flat 2D plane that the floating 3D cube sits in front
                // of. The 2D-under layer (submitted before the projection).
                bool check = (((x / 32) + (y / 32)) & 1) != 0;
                px[0] = check ? 200 : 90;  // B
                px[1] = check ? 120 : 40;  // G
                px[2] = 0;                 // R
                px[3] = 255;               // opaque
            } else if (variant == 3) {
                // #491 part 3 backdrop (semi-transparent): coarse magenta
                // checker at ~50% alpha, PREMULTIPLIED (rgb already scaled by
                // a=0.5). The desktop must show through it (`desktop ⊕ backdrop`)
                // — the case the runtime-only prototype could NOT do, the whole
                // point of routing the backdrop through the DP.
                bool check = (((x / 32) + (y / 32)) & 1) != 0;
                if (check) {
                    px[0] = 110; px[1] = 0; px[2] = 110; px[3] = 128; // 50% magenta (premul)
                } else {
                    px[0] = 0; px[1] = 90; px[2] = 90; px[3] = 128;   // 50% teal (premul)
                }
            } else if (variant == 0) {
                bool inBorder = (x < border || y < border || x >= w - border || y >= h - border);
                if (inBorder) {
                    px[0] = 0; px[1] = 128; px[2] = 0; px[3] = 128; // half-transparent green (premul)
                } else {
                    bool check = (((x / 8) + (y / 8)) & 1) != 0;
                    uint8_t v = check ? 235 : 40;
                    px[0] = v; px[1] = v; px[2] = v; px[3] = 255; // opaque checker
                }
            } else {
                bool stripe = (((x + y) / 16) & 1) != 0;
                if (stripe) {
                    px[0] = 255; px[1] = 255; px[2] = 255; px[3] = 255; // opaque white
                } else {
                    px[0] = 0; px[1] = 165; px[2] = 255; px[3] = 128; // UNPREMULTIPLIED orange a=128
                }
            }
        }
    }

    // Host-visible staging buffer.
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;
    VkBufferCreateInfo bci = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = buf.size();
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(renderer->device, &bci, nullptr, &staging) != VK_SUCCESS) {
        LOG_ERROR("Local2D panel: staging buffer create failed");
        return false;
    }
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(renderer->device, staging, &mr);
    uint32_t memType = FindMemoryTypeIdx(renderer->physicalDevice, mr.memoryTypeBits,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (memType == UINT32_MAX) {
        LOG_ERROR("Local2D panel: no host-visible memory type");
        vkDestroyBuffer(renderer->device, staging, nullptr);
        return false;
    }
    VkMemoryAllocateInfo mai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = memType;
    vkAllocateMemory(renderer->device, &mai, nullptr, &stagingMem);
    vkBindBufferMemory(renderer->device, staging, stagingMem, 0);
    void* mapped = nullptr;
    vkMapMemory(renderer->device, stagingMem, 0, buf.size(), 0, &mapped);
    memcpy(mapped, buf.data(), buf.size());
    vkUnmapMemory(renderer->device, stagingMem);

    // Copy staging → image, then transition to SHADER_READ_ONLY for sampling.
    // One-off (static content, filled once): the ring's sanctioned blocking path.
    renderer->ring.submitImmediate([&](VkCommandBuffer cmd) {
        VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &b);

        VkBufferImageCopy region = {};
        region.bufferRowLength = w;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageOffset = {0, 0, 0};
        region.imageExtent = {w, h, 1};
        vkCmdCopyBufferToImage(cmd, staging, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                             nullptr, 0, nullptr, 1, &b);
    });
    vkDestroyBuffer(renderer->device, staging, nullptr);
    vkFreeMemory(renderer->device, stagingMem, nullptr);

    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(out.swapchain, &ri);
    return true;
}

static void RenderThreadFunc(
    HWND hwnd,
    XrSessionManager* xr,
    VkRenderer* renderer,
    HudRenderer* hud,
    uint32_t hudWidth,
    uint32_t hudHeight,
    VkBuffer hudStagingBuffer,
    void* hudStagingMapped,
    std::vector<XrSwapchainImageVulkanKHR>* hudSwapchainImages)
{
    LOG_INFO("[RenderThread] Started");

    PerformanceStats perfStats = {};
    perfStats.lastTime = std::chrono::high_resolution_clock::now();

    // DXR_TESTAPP_MAX_HZ — unconditional app-side frame cap, default off.
    // Lets a run drive the app below the panel refresh so the runtime's repaint
    // path can be measured against a slow producer. Deliberately unconditional:
    // it never ramps back up, unlike an idle throttle.
    int capHz = 0;
    if (const char *capEnv = getenv("DXR_TESTAPP_MAX_HZ")) {
        capHz = atoi(capEnv);
        if (capHz < 0) capHz = 0;
        if (capHz > 240) capHz = 240;
    }
    const std::chrono::nanoseconds capInterval(capHz > 0 ? 1000000000LL / capHz : 0);
    std::chrono::steady_clock::time_point capNext = std::chrono::steady_clock::now();
    if (capHz > 0) {
        LOG_WARN("[RenderThread] DXR_TESTAPP_MAX_HZ=%d — app frame cap active (min interval %.2f ms)",
                 capHz, capInterval.count() / 1e6);
    } else {
        LOG_INFO("[RenderThread] DXR_TESTAPP_MAX_HZ unset — no app frame cap");
    }

    while (g_running.load() && !xr->exitRequested) {
        // Frame cap: hold the top of the loop until the minimum interval has
        // elapsed. Coarse sleep for the bulk, then yield-spin for the tail so
        // the cadence does not inherit the ~15 ms scheduler granularity. If we
        // fell behind, resync to now rather than bursting to catch up.
        if (capHz > 0) {
            auto now = std::chrono::steady_clock::now();
            if (capNext > now) {
                // Sleep only — NO yield-spin. Kept identical to the d3d11 app so
                // the capped-VK vs capped-D3D11 comparison isolates the API, not
                // the pacing code. (A spin was measured to steal from the
                // runtime's repaint thread and was removed from both.)
                std::this_thread::sleep_for(capNext - now);
                now = std::chrono::steady_clock::now();
            }
            capNext = (capNext + capInterval > now) ? capNext + capInterval : now + capInterval;
        }

        InputState inputSnapshot;
        bool resetRequested = false;
        uint32_t windowW, windowH;
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            inputSnapshot = g_inputState;
            resetRequested = g_inputState.resetViewRequested;
            g_inputState.resetViewRequested = false;
            g_inputState.fullscreenToggleRequested = false;
            g_inputState.eyeTrackingModeToggleRequested = false;
            // ModeSwitch consumes the V/0-8 flags off inputSnapshot (captured
            // above); clear them on the shared state so they fire exactly once.
            g_inputState.cycleRenderingModeRequested = false;
            g_inputState.absoluteRenderingModeRequested = -1;
            windowW = g_windowWidth;
            windowH = g_windowHeight;
        }

        // Rendering mode requests (V=cycle, 0-8=absolute) through the shared
        // ModeSwitch sequencer: eases viewParams.ipdFactor around the switch and
        // fires xrRequestDisplayRenderingModeDXR on the right frame. The ramped
        // ipd lands on inputSnapshot.viewParams.ipdFactor, which the render path
        // reads. The runtime owns current mode via xr->currentModeIndex.
        XrSessionUpdateModeSwitch(*xr, inputSnapshot, perfStats.deltaTime);
        // Handle eye tracking mode toggle (T key)
        // MANUAL eye-tracking demo: the app's own tracker-loss transition (the
        // display does nothing in MANUAL). Its depth factor multiplies the rig's
        // ipdFactor below; LENS_2D also asks for the lens.
        {
            bool lossCycle = g_lossPresetCycleRequested.exchange(false);
            // A mode that advertises no viewer tracking has no face to lose: the bar
            // says "No tracking" (decided from the runtime's per-mode hasTracking).
            g_lossDirector.SetModeTracking(g_modeTracking.Update(xr->pfnEnumerateDisplayRenderingModesEXT, xr->session,
                                                                 xr->currentModeIndex, perfStats.deltaTime));
            g_lossDirector.SetMode3D(xr->renderingModeCount == 0 || xr->renderingModeDisplay3D[xr->currentModeIndex]);
            dxr_demo::TrackingLossStep(
                g_lossDirector, perfStats.deltaTime,
                xr->activeEyeTrackingMode == XR_EYE_TRACKING_MODE_MANUAL_DXR, xr->isEyeTracking, &lossCycle,
                [](const char *line) { LOG_INFO("%s", line); },
                [xr](int lens) {
                    return xr->pfnRequestDisplayModeEXT != nullptr && xr->session != XR_NULL_HANDLE &&
                           XR_SUCCEEDED(xr->pfnRequestDisplayModeEXT(
                               xr->session, lens ? XR_DISPLAY_MODE_3D_DXR : XR_DISPLAY_MODE_2D_DXR));
                });
        }

        if (inputSnapshot.eyeTrackingModeToggleRequested) {
            if (xr->pfnRequestEyeTrackingModeEXT && xr->session != XR_NULL_HANDLE) {
                XrEyeTrackingModeDXR newMode = (xr->activeEyeTrackingMode == XR_EYE_TRACKING_MODE_MANAGED_DXR)
                    ? XR_EYE_TRACKING_MODE_MANUAL_DXR : XR_EYE_TRACKING_MODE_MANAGED_DXR;
                XrResult etResult = xr->pfnRequestEyeTrackingModeEXT(xr->session, newMode);
                LOG_INFO("Eye tracking mode -> %s (%s)",
                    newMode == XR_EYE_TRACKING_MODE_MANUAL_DXR ? "MANUAL" : "MANAGED",
                    XR_SUCCEEDED(etResult) ? "OK" : "unsupported");
            }
        }

        UpdatePerformanceStats(perfStats);
        UpdateCameraMovement(inputSnapshot, perfStats.deltaTime, xr->displayHeightM);

        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            g_inputState.cameraPosX = inputSnapshot.cameraPosX;
            g_inputState.cameraPosY = inputSnapshot.cameraPosY;
            g_inputState.cameraPosZ = inputSnapshot.cameraPosZ;
            if (resetRequested) {
                g_inputState.yaw = inputSnapshot.yaw;
                g_inputState.pitch = inputSnapshot.pitch;
                g_inputState.viewParams = inputSnapshot.viewParams;
            }
        }

        // Cube spin speed is agent-settable via cube-vk__set_spin (#457)
        UpdateScene(*renderer, perfStats.deltaTime, xr->spinSpeed);
        PollEvents(*xr);

        // #542 'H': hardware-state-only toggle for the current mode.
        {
            // A mode change resets the hardware to the new mode's default —
            // drop the local override note so the next H starts from there.
            if (g_hwOverrideActive && xr->currentModeIndex != g_hwOverrideModeIndex) {
                g_hwOverrideActive = false;
            }
            if (g_hwToggleRequested.exchange(false)) {
                if (xr->pfnRequestDisplayModeEXT != nullptr && xr->session != XR_NULL_HANDLE &&
                    xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount) {
                    bool mode_default_3d = xr->renderingModeDisplay3D[xr->currentModeIndex];
                    bool cur_3d = g_hwOverrideActive ? g_hwOverride3D : mode_default_3d;
                    bool want_3d = !cur_3d;
                    XrResult hres = xr->pfnRequestDisplayModeEXT(xr->session,
                        want_3d ? XR_DISPLAY_MODE_3D_DXR : XR_DISPLAY_MODE_2D_DXR);
                    if (XR_SUCCEEDED(hres)) {
                        g_hwOverrideActive = (want_3d != mode_default_3d);
                        g_hwOverride3D = want_3d;
                        g_hwOverrideModeIndex = xr->currentModeIndex;
                    }
                    LOG_INFO("[#542] H: hardware-only -> %s (mode %u unchanged, rc=0x%x)",
                        want_3d ? "3D" : "2D", xr->currentModeIndex, (unsigned)hres);
                } else {
                    LOG_INFO("[#542] H: xrRequestDisplayModeDXR unavailable");
                }
            }
        }

        if (xr->sessionRunning) {
            XrFrameState frameState;
            LOG_INFO("[FRAME] Calling BeginFrame (xrWaitFrame + xrBeginFrame)...");
            if (BeginFrame(*xr, frameState)) {
                // Stylus mode: sync + locate the pen at this frame's display time, in
                // the space the views are located in; RenderScene draws the list.
                if (g_stylusMode) {
                    dxr::StylusUpdate(g_stylus, xr->session, xr->localSpace, frameState.predictedDisplayTime, XR_NULL_HANDLE);
                    dxr::StylusBuildDraws(g_stylus, 1.0f, g_stylusDraws);
                    renderer->stylusDraws = &g_stylusDraws;
                }
                LOG_INFO("[FRAME] BeginFrame OK, shouldRender=%d, displayTime=%lld",
                    frameState.shouldRender, (long long)frameState.predictedDisplayTime);
                // Get N-view mode info from enumerated rendering modes
                bool monoMode = (xr->renderingModeCount > 0 && !xr->renderingModeDisplay3D[xr->currentModeIndex]);
                if (xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount) {
                    xr->recommendedViewScaleX = xr->renderingModeScaleX[xr->currentModeIndex];
                    xr->recommendedViewScaleY = xr->renderingModeScaleY[xr->currentModeIndex];
                }
                uint32_t modeViewCount = (xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount)
                    ? xr->renderingModeViewCounts[xr->currentModeIndex] : 2;
                uint32_t tileColumns = (xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount)
                    ? xr->renderingModeTileColumns[xr->currentModeIndex] : 2;
                uint32_t tileRows = (xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount)
                    ? xr->renderingModeTileRows[xr->currentModeIndex] : 1;
                int eyeCount = monoMode ? 1 : (int)modeViewCount;

                // ADR-041: the layer carries the LOCATED count, not the active
                // mode's. xrLocateViews always reports the view configuration's
                // count, so it is known before the frame; only eyeCount of them
                // are rendered and the tail is aliased below.
                uint32_t locatedCount = !xr->configViews.empty()
                                            ? (uint32_t)xr->configViews.size()
                                            : (uint32_t)eyeCount;
                if (locatedCount > 8)
                    locatedCount = 8; // rawViews[] capacity
                if (eyeCount > (int)locatedCount)
                    eyeCount = (int)locatedCount;

                // Dynamic arrays for N-view rendering
                std::vector<XrCompositionLayerProjectionView> projectionViews(
                    locatedCount, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
                bool rendered = false;
                bool hudSubmitted = false;

                if (frameState.shouldRender) {
                    LOG_INFO("[FRAME] Calling LocateViews...");
                    if (LocateViews(*xr, frameState.predictedDisplayTime,
                        inputSnapshot.cameraPosX, inputSnapshot.cameraPosY, inputSnapshot.cameraPosZ,
                        inputSnapshot.yaw, inputSnapshot.pitch,
                        inputSnapshot.viewParams)) {
                        LOG_INFO("[FRAME] LocateViews OK");

                        // Get raw view poses for projection views.
                        // Use DISPLAY space when available: it is physically anchored to the
                        // display center and unaffected by recentering, which is the correct
                        XrViewLocateInfo locateInfo = {XR_TYPE_VIEW_LOCATE_INFO};
                        locateInfo.viewConfigurationType = xr->viewConfigType;
                        locateInfo.displayTime = frameState.predictedDisplayTime;
                        locateInfo.space = xr->localSpace;

                        XrViewState viewState = {XR_TYPE_VIEW_STATE};
                        uint32_t viewCount = 8;
                        XrView rawViews[8];
                        for (uint32_t vi = 0; vi < 8; vi++) rawViews[vi] = {XR_TYPE_VIEW};

                        // XR_DXR_view_rig raw-channel verification (#396 W7):
                        // chain XrViewDisplayRawDXR so the runtime reports the
                        // DP's full per-view eye set. Logged once below to
                        // confirm eyeCountOutput == viewCount with sane
                        // positions (esp. in >2-view modes, where the DP — not
                        // the runtime — fills N).
                        XrViewDisplayRawDXR rawProbe = {XR_TYPE_VIEW_DISPLAY_RAW_DXR};
                        if (g_hasViewRigExt) {
                            viewState.next = &rawProbe;
                        }

                        // Multi-screen M3/M6 (ADR-041 + XR_DXR_display_info
                        // v22): how many located views are live this frame,
                        // and which of them belong to which display when the
                        // window spans displays — chained in front of whatever
                        // the rig probe put there. Same as cube_handle_d3d11_win
                        // and cube_handle_vk_linux.
                        XrViewActivityStateDXR viewActivity = {XR_TYPE_VIEW_ACTIVITY_STATE_DXR};
                        XrViewDisplayBindingDXR viewBindingStorage[4] = {};
                        XrViewDisplayBindingsDXR viewBindings = {XR_TYPE_VIEW_DISPLAY_BINDINGS_DXR};
                        viewBindings.bindingCapacityInput = 4;
                        viewBindings.bindings = viewBindingStorage;
                        viewBindings.next = viewState.next;
                        viewActivity.next = &viewBindings;
                        viewState.next = &viewActivity;

                        // XR_DXR_view_rig (#396 W7): drive the runtime rig
                        // matching the app's current mode (C selects the rig)
                        // with the app's tunables — the runtime owns the window
                        // resolve and the Kooima math, and returns render-ready
                        // XrView{pose, fov}. Per-locate semantics: chain the
                        // rig on every consume locate.
                        const bool useAppProjection =
                            xr->hasDisplayInfoExt && xr->displayWidthM > 0.0f && g_hasViewRigExt;
                        const bool rigCamera = useAppProjection && inputSnapshot.cameraMode;
                        XrCameraRigDXR cameraRig = {XR_TYPE_CAMERA_RIG_DXR};
                        XrDisplayRigDXR displayRig = {XR_TYPE_DISPLAY_RIG_DXR};
                        XrPosef rigPose = {{0, 0, 0, 1}, {0, 0, 0}};
                        if (useAppProjection) {
                            XMVECTOR rigOri = XMQuaternionRotationRollPitchYaw(
                                inputSnapshot.pitch, inputSnapshot.yaw, 0);
                            XMFLOAT4 rq;
                            XMStoreFloat4(&rq, rigOri);
                            rigPose.orientation = {rq.x, rq.y, rq.z, rq.w};
                            rigPose.position = {inputSnapshot.cameraPosX, inputSnapshot.cameraPosY,
                                                inputSnapshot.cameraPosZ};
                            if (rigCamera) {
                                cameraRig.pose = rigPose;
                                cameraRig.ipdFactor = inputSnapshot.viewParams.ipdFactor * g_lossDirector.Ipd();
                                cameraRig.parallaxFactor = inputSnapshot.viewParams.parallaxFactor;
                                cameraRig.convergenceDiopters = inputSnapshot.viewParams.invConvergenceDistance;
                                cameraRig.verticalFov =
                                    2.0f * atanf(CAMERA_HALF_TAN_VFOV / inputSnapshot.viewParams.zoomFactor);
                                // metersToVirtual carries the eye scale the C-toggle
                                // converter derived from the display rig, so the
                                // camera rig reproduces the display rig exactly.
                                cameraRig.metersToVirtual = inputSnapshot.viewParams.cameraM2v;
                                locateInfo.next = &cameraRig;
                            } else {
                                displayRig.pose = rigPose;
                                displayRig.virtualDisplayHeight =
                                    inputSnapshot.viewParams.virtualDisplayHeight / inputSnapshot.viewParams.scaleFactor;
                                displayRig.ipdFactor = inputSnapshot.viewParams.ipdFactor * g_lossDirector.Ipd();
                                displayRig.parallaxFactor = inputSnapshot.viewParams.parallaxFactor;
                                displayRig.perspectiveFactor = inputSnapshot.viewParams.perspectiveFactor;
                                locateInfo.next = &displayRig;
                            }
                        }
                        xrLocateViews(xr->session, &locateInfo, &viewState, 8, &viewCount, rawViews);
                        LOG_INFO("[FRAME] Raw LocateViews done");

                        // Multi-screen M3/M6: with the window spanning displays
                        // the runtime hands out one view set per display; render
                        // ALL of them (the sum is activeViewCount), each set's
                        // local view j into tile j at that display's segment
                        // rect (placed below once the tile size is known). A
                        // 2D mode routes too: one view per display, each framed
                        // for that display's part of the window.
                        const bool routedViews =
                            xr->viewConfigType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR &&
                            viewBindings.bindingCountOutput > 0 && viewBindings.bindingCountOutput <= 4;
                        if (routedViews) {
                            int routedEyes = 0;
                            for (uint32_t b = 0; b < viewBindings.bindingCountOutput; b++) {
                                const int end =
                                    (int)(viewBindingStorage[b].firstView + viewBindingStorage[b].viewCount);
                                if (end > routedEyes) routedEyes = end;
                            }
                            if (routedEyes > (int)locatedCount) routedEyes = (int)locatedCount;
                            if (routedEyes > 0) eyeCount = routedEyes;
                        }
                        // 2D with ONE view for the whole window (not routed).
                        const bool monoOneView = monoMode && !routedViews;
                        {
                            // Log the bindings when they change (one line, never per frame).
                            static std::string lastBindings;
                            std::string now = routedViews ? "routed" : "single";
                            for (uint32_t b = 0; routedViews && b < viewBindings.bindingCountOutput; b++) {
                                const XrViewDisplayBindingDXR& vb = viewBindingStorage[b];
                                char buf[160];
                                snprintf(buf, sizeof(buf), " [display 0x%llx views %u..%u at %d,%d %dx%d]",
                                         (unsigned long long)vb.displayId, vb.firstView,
                                         vb.firstView + vb.viewCount - 1, vb.segmentRect.offset.x,
                                         vb.segmentRect.offset.y, vb.segmentRect.extent.width,
                                         vb.segmentRect.extent.height);
                                now += buf;
                            }
                            if (now != lastBindings) {
                                LOG_INFO("view sets: %s (activeViewCount=%u, rendering %d)", now.c_str(),
                                         viewActivity.activeViewCount, eyeCount);
                                lastBindings = now;
                            }
                        }

                        // Capture the runtime's resolved CANVAS size (the window
                        // client area in meters) into g_inputState so next frame's
                        // snapshot feeds the C-toggle / SPACE-reset converter the
                        // physical_height_m the rig math runs on.
                        if (g_hasViewRigExt && rawProbe.canvasSizeMeters.height > 0.0f) {
                            std::lock_guard<std::mutex> lock(g_inputMutex);
                            g_inputState.canvasWidthM = rawProbe.canvasSizeMeters.width;
                            g_inputState.canvasHeightM = rawProbe.canvasSizeMeters.height;
                        }

                        // XR_DXR_view_rig raw-channel verification (#396 W7):
                        // one-shot proof the raw channel reports the DP's full
                        // per-view set.
                        if (g_hasViewRigExt) {
                            static int rawLogged = 0;
                            if (rawLogged < 3) {
                                rawLogged++;
                                LOG_INFO("view-rig RAW: eyeCountOutput=%u viewCount=%u isTracking=%d",
                                         rawProbe.eyeCountOutput, viewCount, (int)rawProbe.isTracking);
                                for (uint32_t i = 0; i < rawProbe.eyeCountOutput && i < 8; i++) {
                                    LOG_INFO("  rawEyes[%u]=(%.4f,%.4f,%.4f)", i, rawProbe.rawEyes[i].x,
                                             rawProbe.rawEyes[i].y, rawProbe.rawEyes[i].z);
                                }
                            }
                        }

                        // Max per-tile capacity from swapchain
                        uint32_t maxTileW = tileColumns > 0 ? xr->swapchain.width / tileColumns : xr->swapchain.width;
                        uint32_t maxTileH = tileRows > 0 ? xr->swapchain.height / tileRows : xr->swapchain.height;

                        // Compute render dims: mono uses full swapchain, stereo uses tile-sized
                        uint32_t renderW, renderH;
                        if (monoMode) {
                            // 2D: the single view fills the full content region —
                            // window × the active mode's view scale (#575; same
                            // window×scale recipe the 3D branch uses). Dropping the
                            // scale here left the view under-filling the 2D tile →
                            // content shifted left + right eye black.
                            renderW = (uint32_t)(windowW * xr->recommendedViewScaleX);
                            renderH = (uint32_t)(windowH * xr->recommendedViewScaleY);
                            if (renderW > xr->swapchain.width) renderW = xr->swapchain.width;
                            if (renderH > xr->swapchain.height) renderH = xr->swapchain.height;
                        } else {
                            renderW = (uint32_t)(windowW * xr->recommendedViewScaleX);
                            renderH = (uint32_t)(windowH * xr->recommendedViewScaleY);
                            if (renderW > maxTileW) renderW = maxTileW;
                            if (renderH > maxTileH) renderH = maxTileH;
                        }

                        // --- Consume the runtime's render-ready XrView{pose, fov} ---
                        // Only clip policy (near/far + the GL→[0,1] depth remap)
                        // stays app-side, by design (fov is clip-independent).
                        // Camera rig: same absolute clip as the old app-side
                        // camera path. Display rig: ZDP-anchored clip (near =
                        // ez - vH, far = ez + 1000·vH; ez = rig-local z of the
                        // view pose).
                        std::vector<RigView> stereoViews(eyeCount);
                        if (useAppProjection) {
                            const float rigVH =
                                inputSnapshot.viewParams.virtualDisplayHeight / inputSnapshot.viewParams.scaleFactor;
                            for (int i = 0; i < eyeCount; i++) {
                                const XrView& v = rawViews[(i < (int)viewCount) ? i : 0];
                                ViewMatrixFromXrPose(v.pose, stereoViews[i].view_matrix);
                                float nearZ = 0.01f, farZ = 100.0f;
                                if (!rigCamera) {
                                    float ez = RigLocalEyeZ(rigPose, v.pose.position);
                                    nearZ = (ez - rigVH > 0.001f) ? (ez - rigVH) : 0.001f;
                                    farZ = ez + 1000.0f * rigVH;
                                }
                                ProjectionFromXrFov(v.fov, nearZ, farZ, stereoViews[i].projection_matrix);
                                convert_projection_gl_to_zero_to_one(stereoViews[i].projection_matrix);
                                stereoViews[i].fov = v.fov;
                            }
                        }

                        rendered = true;

                        // For mono: compute center eye position and projection
                        XMMATRIX monoViewMatrix, monoProjMatrix;
                        XrPosef monoPose = rawViews[0].pose;
                        if (monoMode) {
                            // Center eye = average of all view positions
                            monoPose.position = {0, 0, 0};
                            int cnt = 0;
                            for (uint32_t v = 0; v < viewCount && v < 8; v++) {
                                monoPose.position.x += rawViews[v].pose.position.x;
                                monoPose.position.y += rawViews[v].pose.position.y;
                                monoPose.position.z += rawViews[v].pose.position.z;
                                cnt++;
                            }
                            if (cnt > 1) {
                                monoPose.position.x /= cnt;
                                monoPose.position.y /= cnt;
                                monoPose.position.z /= cnt;
                            }

                            // When useAppProjection, mono view+proj come from stereoViews[0]
                            if (!useAppProjection) {
                                monoProjMatrix = xr->projMatrices[0];

                                XMVECTOR centerLocalPos = XMVectorSet(
                                    monoPose.position.x, monoPose.position.y, monoPose.position.z, 0.0f);
                                XMVECTOR localOri = XMVectorSet(
                                    rawViews[0].pose.orientation.x, rawViews[0].pose.orientation.y,
                                    rawViews[0].pose.orientation.z, rawViews[0].pose.orientation.w);
                                float monoM2vView = 1.0f;
                                if (inputSnapshot.viewParams.virtualDisplayHeight > 0.0f && xr->displayHeightM > 0.0f)
                                    monoM2vView = inputSnapshot.viewParams.virtualDisplayHeight / xr->displayHeightM;
                                float eyeScale = inputSnapshot.viewParams.perspectiveFactor * monoM2vView / inputSnapshot.viewParams.scaleFactor;
                                XMVECTOR playerOri = XMQuaternionRotationRollPitchYaw(
                                    inputSnapshot.pitch, inputSnapshot.yaw, 0);
                                XMVECTOR playerPos = XMVectorSet(
                                    inputSnapshot.cameraPosX, inputSnapshot.cameraPosY,
                                    inputSnapshot.cameraPosZ, 0.0f);
                                XMVECTOR worldPos = XMVector3Rotate(centerLocalPos * eyeScale, playerOri) + playerPos;
                                XMVECTOR worldOri = XMQuaternionMultiply(localOri, playerOri);
                                XMMATRIX rot = XMMatrixTranspose(XMMatrixRotationQuaternion(worldOri));
                                XMFLOAT3 wp;
                                XMStoreFloat3(&wp, worldPos);
                                monoViewMatrix = XMMatrixTranslation(-wp.x, -wp.y, -wp.z) * rot;
                            }
                        }

                        uint32_t imageIndex;
                        LOG_INFO("[FRAME] AcquireSwapchainImage...");
                        if (AcquireSwapchainImage(*xr, imageIndex)) {
                            LOG_INFO("[FRAME] Acquired image %u", imageIndex);

                            // Multi-screen M3/M6: per-view placement under routing —
                            // the display's segment rect (window px) scaled into the
                            // tile, edges rounded independently so two segments
                            // sharing a seam share the tile column (as
                            // cube_handle_d3d11_win / cube_handle_vk_linux do).
                            struct ViewPlace {
                                uint32_t tile;
                                int32_t x, y;
                                uint32_t w, h;
                                bool set;
                            };
                            ViewPlace viewPlace[8] = {};
                            if (routedViews && windowW > 0 && windowH > 0) {
                                const float fx = (float)renderW / (float)windowW;
                                const float fy = (float)renderH / (float)windowH;
                                for (uint32_t b = 0; b < viewBindings.bindingCountOutput; b++) {
                                    const XrViewDisplayBindingDXR& vb = viewBindingStorage[b];
                                    const int32_t x0 = (int32_t)lroundf((float)vb.segmentRect.offset.x * fx);
                                    const int32_t y0 = (int32_t)lroundf((float)vb.segmentRect.offset.y * fy);
                                    const int32_t x1 = (int32_t)lroundf(
                                        (float)(vb.segmentRect.offset.x + vb.segmentRect.extent.width) * fx);
                                    const int32_t y1 = (int32_t)lroundf(
                                        (float)(vb.segmentRect.offset.y + vb.segmentRect.extent.height) * fy);
                                    const uint32_t sw = x1 > x0 ? (uint32_t)(x1 - x0) : 1;
                                    const uint32_t sh = y1 > y0 ? (uint32_t)(y1 - y0) : 1;
                                    for (uint32_t j = 0; j < vb.viewCount && j < tileColumns * tileRows; j++) {
                                        const uint32_t i = vb.firstView + j;
                                        if (i >= 8) break;
                                        viewPlace[i] = {j, x0, y0, sw, sh, true};
                                    }
                                }
                            }

                            // Build per-eye render params for single-pass rendering
                            std::vector<EyeRenderParams> eyeParams(eyeCount);
                            for (int eye = 0; eye < eyeCount; eye++) {
                                // Tile-aware viewport: place each view in the correct tile position
                                uint32_t tileX = monoMode ? 0 : (eye % tileColumns);
                                uint32_t tileY = monoMode ? 0 : (eye / tileColumns);
                                uint32_t vpX = tileX * renderW;
                                uint32_t vpY = tileY * renderH;
                                uint32_t vpW = renderW;
                                uint32_t vpH = renderH;
                                if (routedViews && eye < 8 && viewPlace[eye].set) {
                                    // Routed: this view's own segment of its tile.
                                    vpX = (viewPlace[eye].tile % tileColumns) * renderW + (uint32_t)viewPlace[eye].x;
                                    vpY = (viewPlace[eye].tile / tileColumns) * renderH + (uint32_t)viewPlace[eye].y;
                                    vpW = viewPlace[eye].w;
                                    vpH = viewPlace[eye].h;
                                }
                                eyeParams[eye].viewportX = vpX;
                                eyeParams[eye].viewportY = vpY;
                                eyeParams[eye].width = vpW;
                                eyeParams[eye].height = vpH;
                                if (useAppProjection) {
                                    int vi = monoOneView ? 0 : eye;
                                    eyeParams[eye].viewMatrix = ColumnMajorToXMMatrix(stereoViews[vi].view_matrix);
                                    eyeParams[eye].projMatrix = ColumnMajorToXMMatrix(stereoViews[vi].projection_matrix);
                                } else if (monoOneView) {
                                    eyeParams[eye].viewMatrix = monoViewMatrix;
                                    eyeParams[eye].projMatrix = monoProjMatrix;
                                } else {
                                    int vi = eye < (int)viewCount ? eye : 0;
                                    eyeParams[eye].viewMatrix = xr->viewMatrices[vi];
                                    eyeParams[eye].projMatrix = xr->projMatrices[vi];
                                }
                            }

                            // Weave QA: the pattern in place of the cube, in 2D (mono) too.
                            const bool patternDrawn =
                                g_weavePattern.active() &&
                                WeavePatternUploadViews(*renderer, imageIndex, (VkFormat)xr->swapchain.format,
                                                        eyeParams.data(), eyeCount);
                            if (!patternDrawn) {
                                RenderScene(*renderer, imageIndex,
                                    xr->swapchain.width, xr->swapchain.height,
                                    eyeParams.data(), eyeCount,
                                    useAppProjection ? 1.0f : inputSnapshot.viewParams.scaleFactor);
                            }

                            for (int eye = 0; eye < eyeCount; eye++) {
                                // The rect each view was rendered into (its tile,
                                // or under routing its segment of the tile).
                                projectionViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                                projectionViews[eye].subImage.swapchain = xr->swapchain.swapchain;
                                projectionViews[eye].subImage.imageRect.offset = {
                                    (int32_t)eyeParams[eye].viewportX, (int32_t)eyeParams[eye].viewportY};
                                projectionViews[eye].subImage.imageRect.extent = {
                                    (int32_t)eyeParams[eye].width,
                                    (int32_t)eyeParams[eye].height
                                };
                                projectionViews[eye].subImage.imageArrayIndex = 0;
                                projectionViews[eye].pose = monoOneView ? monoPose : rawViews[eye < (int)viewCount ? eye : 0].pose;
                                projectionViews[eye].fov = useAppProjection ?
                                    stereoViews[monoOneView ? 0 : eye].fov :
                                    (monoOneView ? rawViews[0].fov : rawViews[eye < (int)viewCount ? eye : 0].fov);
                            }

                            // ADR-041: point the inactive tail
                            // [eyeCount, locatedCount) at view 0's subimage,
                            // keeping each view's own located pose/fov, so the
                            // layer is complete without rendering it.
                            DxrAliasInactiveViews(projectionViews.data(),
                                                  rawViews, locatedCount,
                                                  (uint32_t)eyeCount);

                            // 'I' key: snapshot the multi-view atlas. Skipped
                            // for mono (1×1) layouts.
                            if (inputSnapshot.captureAtlasRequested) {
                                {
                                    std::lock_guard<std::mutex> lk(g_inputMutex);
                                    g_inputState.captureAtlasRequested = false;
                                }
                                dxr_capture::RequestRuntimeAtlasCapture(
                                    *xr, APP_NAME, tileColumns, tileRows, hwnd);
                            }

                            LOG_INFO("[FRAME] ReleaseSwapchainImage...");
                            ReleaseSwapchainImage(*xr);
                            LOG_INFO("[FRAME] Released");
                        } else {
                            LOG_WARN("[FRAME] AcquireSwapchainImage FAILED");
                            rendered = false;
                        }

                        // Render HUD to window-space layer swapchain
                        if (rendered && inputSnapshot.hudVisible && !g_weavePattern.active() && hud && xr->hasHudSwapchain &&
                            hudSwapchainImages) {
                            LOG_INFO("[FRAME] HUD: Acquiring swapchain image...");
                            uint32_t hudImageIndex;
                            if (AcquireHudSwapchainImage(*xr, hudImageIndex)) {
                                LOG_INFO("[FRAME] HUD: Acquired image %u", hudImageIndex);
                                std::wstring sessionText(xr->systemName, xr->systemName + strlen(xr->systemName));
                                sessionText += L"\nSession: ";
                                sessionText += FormatSessionState((int)xr->sessionState);
                                std::wstring modeText = xr->hasWin32WindowBindingExt ?
                                    L"XR_DXR_win32_window_binding: ACTIVE (Vulkan)" :
                                    L"XR_DXR_win32_window_binding: NOT AVAILABLE (Vulkan)";
                                uint32_t dispRenderW, dispRenderH;
                                if (monoMode) {
                                    dispRenderW = (uint32_t)(windowW * xr->recommendedViewScaleX);
                                    dispRenderH = (uint32_t)(windowH * xr->recommendedViewScaleY);
                                    if (dispRenderW > xr->swapchain.width) dispRenderW = xr->swapchain.width;
                                    if (dispRenderH > xr->swapchain.height) dispRenderH = xr->swapchain.height;
                                } else {
                                    dispRenderW = (uint32_t)(windowW * xr->recommendedViewScaleX);
                                    dispRenderH = (uint32_t)(windowH * xr->recommendedViewScaleY);
                                    if (dispRenderW > maxTileW) dispRenderW = maxTileW;
                                    if (dispRenderH > maxTileH) dispRenderH = maxTileH;
                                }
                                std::wstring perfText = FormatPerformanceInfo(perfStats.fps, perfStats.frameTimeMs,
                                    dispRenderW, dispRenderH,
                                    windowW, windowH);
                                std::wstring dispText = FormatDisplayInfo(xr->displayWidthM, xr->displayHeightM,
                                    xr->nominalViewerX, xr->nominalViewerY, xr->nominalViewerZ);
                                dispText += L"\n" + FormatScaleInfo(xr->recommendedViewScaleX, xr->recommendedViewScaleY);
                                dispText += L"\n" + FormatMode(xr->currentModeIndex, xr->pfnRequestDisplayRenderingModeEXT != nullptr,
                                    (xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount) ? xr->renderingModeNames[xr->currentModeIndex] : nullptr,
                                    xr->renderingModeCount,
                                    xr->renderingModeCount > 0 ? xr->renderingModeDisplay3D[xr->currentModeIndex] : true,
                                    xr->renderingModeCount > 0 ? xr->renderingModeIsRequestable[xr->currentModeIndex] : true);
                                if (g_hwOverrideActive) {
                                    dispText += g_hwOverride3D
                                        ? L"\nHW OVERRIDE [H]: 3D (mode default 2D)"
                                        : L"\nHW OVERRIDE [H]: 2D (mode default 3D)";
                                }
                                std::wstring eyeText = FormatEyeTrackingInfo(
                                    xr->eyePositions, (uint32_t)eyeCount,
                                    xr->eyeTrackingActive, xr->isEyeTracking,
                                    xr->activeEyeTrackingMode, xr->supportedEyeTrackingModes);

                                float fwdX = -sinf(inputSnapshot.yaw) * cosf(inputSnapshot.pitch);
                                float fwdY =  sinf(inputSnapshot.pitch);
                                float fwdZ = -cosf(inputSnapshot.yaw) * cosf(inputSnapshot.pitch);
                                std::wstring cameraText = FormatCameraInfo(
                                    inputSnapshot.cameraPosX, inputSnapshot.cameraPosY, inputSnapshot.cameraPosZ,
                                    fwdX, fwdY, fwdZ);
                                float hudM2v = 1.0f;
                                if (inputSnapshot.viewParams.virtualDisplayHeight > 0.0f && xr->displayHeightM > 0.0f)
                                    hudM2v = inputSnapshot.viewParams.virtualDisplayHeight / xr->displayHeightM;
                                std::wstring stereoText = FormatViewParams(
                                    inputSnapshot.viewParams.ipdFactor, inputSnapshot.viewParams.parallaxFactor,
                                    inputSnapshot.viewParams.perspectiveFactor, inputSnapshot.viewParams.scaleFactor);
                                {
                                    wchar_t vhBuf[64];
                                    swprintf(vhBuf, 64, L"\nvHeight: %.3f  m2v: %.3f",
                                        inputSnapshot.viewParams.virtualDisplayHeight, hudM2v);
                                    stereoText += vhBuf;
                                }
                                std::wstring helpText = FormatHelpText(xr->pfnRequestDisplayRenderingModeEXT != nullptr, false, xr->renderingModeCount);

                                uint32_t srcRowPitch = 0;
                                const void* pixels = RenderHudAndMap(*hud, &srcRowPitch, sessionText, modeText, perfText, dispText, eyeText,
                                    cameraText, stereoText, helpText);
                                if (pixels) {
                                    const uint8_t* src = (const uint8_t*)pixels;
                                    uint8_t* dst = (uint8_t*)hudStagingMapped;
                                    for (uint32_t row = 0; row < hudHeight; row++) {
                                        memcpy(dst + row * hudWidth * 4, src + row * srcRowPitch, hudWidth * 4);
                                    }
                                    UnmapHud(*hud);
                                }

                                // Copy staging buffer to HUD swapchain image. The HUD
                                // text (perf line) changes every frame and the shared
                                // staging buffer is rewritten next frame, so this stays
                                // a blocking upload — via the ring's one sanctioned
                                // blocking path (no per-frame cmd alloc). HUD is hidden
                                // by default (Shift+Tab).
                                VkImage hudImg = (*hudSwapchainImages)[hudImageIndex].image;
                                LOG_INFO("[FRAME] HUD: Submitting GPU commands...");
                                renderer->ring.submitImmediate([&](VkCommandBuffer cmdBuf) {
                                    // Barrier: UNDEFINED -> TRANSFER_DST
                                    VkImageMemoryBarrier barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                                    barrier.srcAccessMask = 0;
                                    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                                    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                                    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                                    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                                    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                                    barrier.image = hudImg;
                                    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                                    vkCmdPipelineBarrier(cmdBuf,
                                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                        VK_PIPELINE_STAGE_TRANSFER_BIT,
                                        0, 0, nullptr, 0, nullptr, 1, &barrier);

                                    // Copy buffer to image
                                    VkBufferImageCopy region = {};
                                    region.bufferRowLength = hudWidth;
                                    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                                    region.imageOffset = {0, 0, 0};
                                    region.imageExtent = {hudWidth, hudHeight, 1};
                                    vkCmdCopyBufferToImage(cmdBuf, hudStagingBuffer, hudImg,
                                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

                                    // Barrier: TRANSFER_DST -> COLOR_ATTACHMENT
                                    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                                    barrier.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                                    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                                    barrier.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                                    vkCmdPipelineBarrier(cmdBuf,
                                        VK_PIPELINE_STAGE_TRANSFER_BIT,
                                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                        0, 0, nullptr, 0, nullptr, 1, &barrier);
                                });
                                LOG_INFO("[FRAME] HUD: GPU done");

                                LOG_INFO("[FRAME] HUD: Releasing swapchain image...");
                                ReleaseHudSwapchainImage(*xr);
                                LOG_INFO("[FRAME] HUD: Released");
                                hudSubmitted = true;
                            }
                        }
                    }
                }

                // ADR-041: submit the located count; eyeCount is what was
                // rendered (1 for mono / 2D mode, N for the active 3D mode).
                uint32_t submitViewCount = locatedCount;
                // When transparent_bg is on, ask the runtime to honor the cube's
                // per-pixel alpha when blending the projection layer. Pre-#213
                // apps default to 0 (no source-alpha blend = treat as opaque).
                XrCompositionLayerFlags projLayerFlags = TransparentBackgroundEnabled()
                    ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT
                    : 0;

                // #439 cases 2/3/4 activation: create + fill the panel
                // swapchain(s) (+ the explicit Tier-2 island mask for case 2) a
                // few frames in, once the session is running and dims settled.
                if (g_l2dPanel && !g_l2dActive && rendered &&
                    g_l2dFrameCounter >= g_l2dActivationFrame) {
                    static bool attempted = false;
                    if (!attempted) {
                        attempted = true;
                        uint32_t winW = windowW;
                        uint32_t winH = windowH;
                        uint32_t pw = winW * 3 / 8;
                        uint32_t ph = winH * 5 / 16;
                        // #491 validation aid: DXR_LOCAL2D_OVERCUBE centers the
                        // panel over the cube and uses the diagonal-stripes
                        // variant (translucent orange between opaque white
                        // stripes) — the clearest read of glass-over-3D.
                        const char* oc = getenv("DXR_LOCAL2D_OVERCUBE");
                        bool overCube = (oc && *oc == '1');
                        int p1variant = overCube ? 1 : 0;
                        if (overCube) {
                            g_panel1Rect.offset = {(int32_t)(winW / 2 - pw / 2),
                                                   (int32_t)(winH / 2 - ph / 2)};
                        } else {
                            g_panel1Rect.offset = {(int32_t)(winW / 16), (int32_t)(winH * 9 / 16)};
                        }
                        g_panel1Rect.extent = {(int32_t)pw, (int32_t)ph};
                        bool ok = CreateAndFillL2DPanel(*xr, renderer, pw, ph, p1variant, g_panel1);

                        // #491 part 3 — a large backdrop submitted BEFORE the
                        // projection (an UNDER layer): the flat 2D plane the
                        // transparent-bg cube floats in front of. Variant 2 =
                        // opaque, 3 = semi-transparent (desktop shows through).
                        if (ok && g_l2dBackdropVariant != 0) {
                            uint32_t bw = winW * 3 / 4;
                            uint32_t bh = winH * 3 / 4;
                            g_backdropRect.offset = {(int32_t)(winW / 2 - bw / 2),
                                                     (int32_t)(winH / 2 - bh / 2)};
                            g_backdropRect.extent = {(int32_t)bw, (int32_t)bh};
                            ok = CreateAndFillL2DPanel(*xr, renderer, bw, bh,
                                                       g_l2dBackdropVariant, g_backdrop);
                        }

                        if (ok && g_l2dPanel2) {
                            // Overlaps panel 1's top-right quadrant — list-order
                            // stacking check (panel 2 later = on top).
                            g_panel2Rect.offset = {g_panel1Rect.offset.x + (int32_t)(pw / 2),
                                                   g_panel1Rect.offset.y - (int32_t)(ph / 4)};
                            g_panel2Rect.extent = {(int32_t)pw, (int32_t)ph};
                            ok = CreateAndFillL2DPanel(*xr, renderer, pw, ph, 1, g_panel2);
                        }

                        if (ok && g_l2dMask && g_zone.available && g_zone.pfnCreate &&
                            g_zone.pfnSetRects && g_zone.pfnSubmit) {
                            XrLocal3DZoneMaskCreateInfoDXR mci = {
                                (XrStructureType)XR_TYPE_LOCAL_3D_ZONE_MASK_CREATE_INFO_DXR};
                            mci.maskWidth = 0; // runtime picks the window backing size
                            mci.maskHeight = 0;
                            ok = XR_SUCCEEDED(g_zone.pfnCreate(xr->session, &mci, &g_zone.mask));
                            if (ok) {
                                // Two 3D islands; everything else is 2D (panel
                                // where it covers, desktop where nothing does).
                                XrRect2Di islands[2];
                                islands[0].offset = {(int32_t)(winW * 7 / 16), (int32_t)(winH / 4)};
                                islands[0].extent = {(int32_t)(winW * 7 / 16), (int32_t)(winH / 2)};
                                islands[1].offset = {(int32_t)(winW / 16), (int32_t)(winH / 16)};
                                islands[1].extent = {(int32_t)(winW / 4), (int32_t)(winH / 4)};
                                ok = XR_SUCCEEDED(g_zone.pfnSetRects(
                                    g_zone.mask, 2, islands));
                                if (ok && g_l2dMaskTier3) {
                                  DrawTier3StrokeVk(renderer);
                                }
                                ok = ok && XR_SUCCEEDED(
                                               g_zone.pfnSubmit(g_zone.mask));
                            }
                        }

                        if (ok) {
                            g_l2dActive = true;
                            LOG_INFO("Local2D panels active: panel1 %d,%d %ux%u%s%s",
                                     g_panel1Rect.offset.x, g_panel1Rect.offset.y, pw, ph,
                                     g_l2dPanel2 ? " + panel2 (unpremultiplied, overlapping)" : "",
                                     g_l2dMask ? " + explicit Tier-2 island mask" : " (implicit mask)");
                        } else {
                            LOG_ERROR("Local2D panel activation failed");
                        }
                    }
                }

                // #439 cases 2/3/4: when Local2D panels are active, build the
                // layer list manually (projection + panels in list order) and
                // submit raw — the shared EndFrame helpers don't carry the
                // Local2D layer type.
                if (g_l2dActive && rendered && g_panel1.swapchain != XR_NULL_HANDLE) {
                    XrCompositionLayerProjection projLayer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
                    projLayer.layerFlags = projLayerFlags;
                    projLayer.space = xr->localSpace;
                    projLayer.viewCount = submitViewCount;
                    projLayer.views = projectionViews.data();

                    XrCompositionLayerLocal2DDXR panel1Layer = {
                        (XrStructureType)XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR};
                    XrCompositionLayerLocal2DDXR panel2Layer = {
                        (XrStructureType)XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR};
                    XrCompositionLayerLocal2DDXR backdropLayer = {
                        (XrStructureType)XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR};
                    const XrCompositionLayerBaseHeader* layers[4] = {nullptr, nullptr, nullptr, nullptr};
                    uint32_t layerCount = 0;

                    // #491 part 3 — the backdrop goes BEFORE the projection in
                    // list order (an UNDER layer → flat 2D behind the 3D, routed
                    // to the DP via set_background_2d).
                    if (g_l2dBackdropVariant != 0 && g_backdrop.swapchain != XR_NULL_HANDLE) {
                        backdropLayer.layerFlags = 0; // premultiplied bytes
                        backdropLayer.subImage.swapchain = g_backdrop.swapchain;
                        backdropLayer.subImage.imageRect.offset = {0, 0};
                        backdropLayer.subImage.imageRect.extent = {(int32_t)g_backdrop.w,
                                                                   (int32_t)g_backdrop.h};
                        backdropLayer.subImage.imageArrayIndex = 0;
                        backdropLayer.rect = g_backdropRect;
                        layers[layerCount++] = (XrCompositionLayerBaseHeader*)&backdropLayer;
                    }

                    layers[layerCount++] = (XrCompositionLayerBaseHeader*)&projLayer;

                    panel1Layer.layerFlags = 0; // premultiplied bytes
                    panel1Layer.subImage.swapchain = g_panel1.swapchain;
                    panel1Layer.subImage.imageRect.offset = {0, 0};
                    panel1Layer.subImage.imageRect.extent = {(int32_t)g_panel1.w, (int32_t)g_panel1.h};
                    panel1Layer.subImage.imageArrayIndex = 0;
                    panel1Layer.rect = g_panel1Rect;
                    layers[layerCount++] = (XrCompositionLayerBaseHeader*)&panel1Layer;

                    if (g_l2dPanel2 && g_panel2.swapchain != XR_NULL_HANDLE) {
                        panel2Layer.layerFlags = XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
                        panel2Layer.subImage.swapchain = g_panel2.swapchain;
                        panel2Layer.subImage.imageRect.offset = {0, 0};
                        panel2Layer.subImage.imageRect.extent = {(int32_t)g_panel2.w, (int32_t)g_panel2.h};
                        panel2Layer.subImage.imageArrayIndex = 0;
                        panel2Layer.rect = g_panel2Rect;
                        layers[layerCount++] = (XrCompositionLayerBaseHeader*)&panel2Layer;
                    }

                    XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
                    endInfo.displayTime = frameState.predictedDisplayTime;
                    endInfo.environmentBlendMode = xr->runtimeSupportsAlphaBlend
                        ? XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND
                        : XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                    endInfo.layerCount = layerCount;
                    endInfo.layers = layers;
                    xrEndFrame(xr->session, &endInfo);
                } else if (rendered && hudSubmitted) {
                    LOG_INFO("[FRAME] EndFrameWithWindowSpaceHud (rendered+hud)...");
                    float hudAR = (float)hudWidth / (float)hudHeight;
                    float windowAR = (windowW > 0 && windowH > 0) ? (float)windowW / (float)windowH : 1.0f;
                    float fracW = HUD_WIDTH_FRACTION;
                    float fracH = fracW * windowAR / hudAR;
                    if (fracH > 1.0f) { fracH = 1.0f; fracW = hudAR / windowAR; }
                    EndFrameWithWindowSpaceHud(*xr, frameState.predictedDisplayTime, projectionViews.data(),
                        0.0f, 0.0f, fracW, fracH, 0.0f, submitViewCount,
                        0, 0, -1, -1, projLayerFlags);
                    LOG_INFO("[FRAME] EndFrameWithWindowSpaceHud done");
                } else if (rendered) {
                    LOG_INFO("[FRAME] EndFrame (rendered, no hud)...");
                    EndFrame(*xr, frameState.predictedDisplayTime, projectionViews.data(),
                             submitViewCount, projLayerFlags);
                    LOG_INFO("[FRAME] EndFrame done");
                } else {
                    LOG_INFO("[FRAME] EndFrame (empty frame, rendered=%d shouldRender=%d)...",
                        rendered, frameState.shouldRender);
                    // shouldRender was false or rendering failed - submit empty frame
                    XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
                    endInfo.displayTime = frameState.predictedDisplayTime;
                    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                    endInfo.layerCount = 0;
                    endInfo.layers = nullptr;
                    xrEndFrame(xr->session, &endInfo);
                    LOG_INFO("[FRAME] EndFrame (empty) done");
                }
                g_l2dFrameCounter++;
            } else {
                LOG_WARN("[FRAME] BeginFrame FAILED");
            }
        } else {
            Sleep(100);
        }
    }

    if (xr->exitRequested && g_running.load()) {
        PostMessage(hwnd, WM_CLOSE, 0, 0);
    }

    LOG_INFO("[RenderThread] Exiting");
}

// Global crash handler to log unhandled exceptions before process dies
static LONG WINAPI CrashHandler(EXCEPTION_POINTERS* exInfo) {
    const char* excName = "UNKNOWN";
    switch (exInfo->ExceptionRecord->ExceptionCode) {
        case EXCEPTION_ACCESS_VIOLATION:      excName = "ACCESS_VIOLATION"; break;
        case EXCEPTION_STACK_OVERFLOW:        excName = "STACK_OVERFLOW"; break;
        case EXCEPTION_INT_DIVIDE_BY_ZERO:    excName = "INT_DIVIDE_BY_ZERO"; break;
        case EXCEPTION_ILLEGAL_INSTRUCTION:   excName = "ILLEGAL_INSTRUCTION"; break;
        case EXCEPTION_IN_PAGE_ERROR:         excName = "IN_PAGE_ERROR"; break;
        case EXCEPTION_GUARD_PAGE:            excName = "GUARD_PAGE"; break;
    }
    LOG_ERROR("!!! UNHANDLED EXCEPTION: %s (0x%08X) at address 0x%p !!!",
        excName, exInfo->ExceptionRecord->ExceptionCode,
        exInfo->ExceptionRecord->ExceptionAddress);
    if (exInfo->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
        exInfo->ExceptionRecord->NumberParameters >= 2) {
        LOG_ERROR("    %s address 0x%p",
            exInfo->ExceptionRecord->ExceptionInformation[0] == 0 ? "Reading" : "Writing",
            (void*)exInfo->ExceptionRecord->ExceptionInformation[1]);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    (void)hPrevInstance;

    SetUnhandledExceptionFilter(CrashHandler);

    if (!InitializeLogging(APP_NAME)) {
        MessageBox(nullptr, L"Failed to initialize logging", L"Warning", MB_OK | MB_ICONWARNING);
    }

    LOG_INFO("=== SR Cube OpenXR Ext Vulkan Application ===");

    // #439 Phase 3 — handle + mask + Local2D layer modes (§8 cases 2/3/4).
    {
        const char* e = getenv("DXR_LOCAL2D_PANEL");
        if (e && *e == '1') g_l2dPanel = true;
        e = getenv("DXR_LOCAL2D_MASK");
        if (e && (*e == '1' || *e == '3')) {
          g_l2dMask = true;
          g_l2dMaskTier3 = (*e == '3'); // #2342
        }
        e = getenv("DXR_LOCAL2D_PANEL2");
        if (e && *e == '1') g_l2dPanel2 = true;
        e = getenv("DXR_LOCAL2D_ACTIVATION_FRAME");
        if (e != nullptr && *e != 0) {
            const long f = strtol(e, nullptr, 10);
            if (f > 0) g_l2dActivationFrame = f;
        }
        // #491 part 3 — DXR_LOCAL2D_BACKDROP=1 ⟹ opaque backdrop (variant 2);
        // =2 ⟹ semi-transparent backdrop (variant 3, desktop shows through).
        // Either implies the Local2D panel path is active.
        e = getenv("DXR_LOCAL2D_BACKDROP");
        if (e && (*e == '1' || *e == '2')) {
            g_l2dBackdropVariant = (*e == '2') ? 3 : 2;
            g_l2dPanel = true;
        }
        if (g_l2dPanel) {
            LOG_INFO("DXR_LOCAL2D_PANEL=1 — Local2D panel layer%s%s%s",
                g_l2dPanel2 ? " + panel2 (unpremultiplied, overlapping)" : "",
                g_l2dMask ? " + explicit Tier-2 island mask" : " (implicit mask)",
                g_l2dBackdropVariant == 2 ? " + opaque 2D-under backdrop" :
                g_l2dBackdropVariant == 3 ? " + semi-transparent 2D-under backdrop" : "");
        }
    }

    HWND hwnd = CreateAppWindow(hInstance, g_windowWidth, g_windowHeight);
    if (!hwnd) {
        LOG_ERROR("Failed to create window");
        ShutdownLogging();
        return 1;
    }

    // Initialize OpenXR (discovers Vulkan extension availability)
    XrSessionManager xr = {};
    g_xr = &xr;
    // Stylus mode: `--stylus` on the command line or DXR_STYLUS=1. The
    // extension is enabled at xrCreateInstance only when asked for.
    g_stylusMode = (lpCmdLine != nullptr && strstr(lpCmdLine, "--stylus") != nullptr) ||
                   dxr::StylusRequested(0, nullptr);
    g_stylusRequested = g_stylusMode;

    if (!InitializeOpenXR(xr)) {
        LOG_ERROR("OpenXR initialization failed");
        g_xr = nullptr;
        ShutdownLogging();
        return 1;
    }

    {
        std::string bad;
        if (g_weavePattern.loadFromEnvironment(bad)) {
            if (!bad.empty()) {
                LOG_ERROR("weave pattern: cannot load %s", bad.c_str());
                CleanupOpenXR(xr);
                g_xr = nullptr;
                ShutdownLogging();
                return 3;
            }
            LOG_INFO("weave pattern: %d image(s), %d ms each, full screen", (int)g_weavePattern.images.size(),
                     g_weavePattern.periodMs);
        }
    }

    // INV-1.3: open on the 3D panel (#715) — one-shot move to the panel's
    // desktop position reported by xrGetSystemProperties (virtual-screen
    // coords, top-down; (0,0) = primary/unknown is safe), BEFORE
    // xrCreateSession so the display processor tracks the window on the
    // panel from the start.
    SetWindowPos(hwnd, nullptr, g_displayScreenLeft, g_displayScreenTop, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    // Weave QA: fill the panel BEFORE the session starts, so the display processor sees the
    // window on the panel from the first frame (one 3D request, no 2D->3D flip).
    if (g_weavePattern.active() && !g_fullscreen) {
        g_fullscreenOnPanel = true;
        g_panelPxW = xr.displayPixelWidth;
        g_panelPxH = xr.displayPixelHeight;
        ToggleFullscreen(hwnd);
    }

    // Get Vulkan graphics requirements (must be called before creating Vulkan instance per spec)
    if (!GetVulkanGraphicsRequirements(xr)) {
        LOG_ERROR("Failed to get Vulkan graphics requirements");
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Create Vulkan instance with required extensions from the runtime
    VkInstance vkInstance = VK_NULL_HANDLE;
    if (!CreateVulkanInstance(xr, vkInstance)) {
        LOG_ERROR("Vulkan instance creation failed");
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Get physical device selected by the runtime
    VkPhysicalDevice physDevice = VK_NULL_HANDLE;
    if (!GetVulkanPhysicalDevice(xr, vkInstance, physDevice)) {
        LOG_ERROR("Failed to get Vulkan physical device");
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Find graphics queue family
    uint32_t queueFamilyIndex = 0;
    if (!FindGraphicsQueueFamily(physDevice, queueFamilyIndex)) {
        LOG_ERROR("No graphics queue family found");
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Create logical device
    VkDevice vkDevice = VK_NULL_HANDLE;
    VkQueue graphicsQueue = VK_NULL_HANDLE;
    if (!CreateVulkanDevice(xr, physDevice, queueFamilyIndex, vkDevice, graphicsQueue)) {
        LOG_ERROR("Vulkan device creation failed");
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Create session
    if (!CreateSession(xr, vkInstance, physDevice, vkDevice, queueFamilyIndex, 0, hwnd)) {
        LOG_ERROR("OpenXR session creation failed");
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    if (!CreateSpaces(xr)) {
        LOG_ERROR("Reference space creation failed");
        CleanupOpenXR(xr);
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
        ShutdownLogging();
        return 1;
    }

    // Stylus mode: bind the MX Ink profile. Failure downgrades to the plain cube.
    if (g_stylusMode) {
        LOG_INFO("Stylus mode ENABLED (--stylus): logitech/mx_ink_stylus_logitech tip + aim + force + haptic");
        g_stylus.log = StylusLogToApp;
        if (!g_hasMxInkExt) {
            LOG_ERROR("stylus: XR_LOGITECH_mx_ink_stylus_interaction not available on this runtime");
            g_stylusMode = false;
        } else if (!dxr::StylusSetup(g_stylus, xr.instance, xr.session, XR_NULL_HANDLE)) {
            LOG_ERROR("stylus: setup failed - continuing without stylus mode");
            g_stylusMode = false;
        }
    }

    if (!CreateSwapchain(xr)) {
        LOG_ERROR("Swapchain creation failed");
        CleanupOpenXR(xr);
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
        ShutdownLogging();
        return 1;
    }

    // Enumerate Vulkan swapchain images (single SBS swapchain)
    std::vector<XrSwapchainImageVulkanKHR> swapchainImages;
    {
        uint32_t count = xr.swapchain.imageCount;
        swapchainImages.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
        xrEnumerateSwapchainImages(xr.swapchain.swapchain, count, &count,
            (XrSwapchainImageBaseHeader*)swapchainImages.data());
        LOG_INFO("Enumerated %u Vulkan swapchain images", count);
    }

    // Initialize Vulkan renderer
    VkFormat colorFormat = (VkFormat)xr.swapchain.format;
    g_vkPhysDevice = physDevice;
    g_vkSwapchainImages = &swapchainImages;
    g_vkColorFormat = colorFormat;
    VkRenderer vkRenderer = {};
    if (!InitializeVkRenderer(vkRenderer, vkDevice, physDevice, graphicsQueue, queueFamilyIndex, colorFormat)) {
        LOG_ERROR("Vulkan renderer initialization failed");
        CleanupOpenXR(xr);
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
        ShutdownLogging();
        return 1;
    }

    // Create framebuffers for swapchain images (single SBS swapchain, eye=0 slot)
    {
        uint32_t count = xr.swapchain.imageCount;
        std::vector<VkImage> images(count);
        for (uint32_t i = 0; i < count; i++) {
            images[i] = swapchainImages[i].image;
        }

        if (!CreateSwapchainFramebuffers(vkRenderer, 0, images.data(), count,
            xr.swapchain.width, xr.swapchain.height, colorFormat)) {
            LOG_ERROR("Failed to create framebuffers");
            CleanupVkRenderer(vkRenderer);
            CleanupOpenXR(xr);
            vkDestroyDevice(vkDevice, nullptr);
            vkDestroyInstance(vkInstance, nullptr);
            ShutdownLogging();
            return 1;
        }
    }

    // Initialize HUD renderer for window-space layer overlay
    uint32_t hudWidth = (uint32_t)(xr.swapchain.width * HUD_WIDTH_FRACTION);
    uint32_t hudHeight = (uint32_t)(xr.swapchain.height * HUD_HEIGHT_FRACTION);

    HudRenderer hudRenderer = {};
    // Skip HUD in shell mode — window-space layers crash in VK IPC path
    bool isWorkspaceSession = (getenv("DISPLAYXR_WORKSPACE_SESSION") != nullptr);
    bool hudOk = !isWorkspaceSession && InitializeHudRenderer(hudRenderer, hudWidth, hudHeight);
    if (isWorkspaceSession) {
        LOG_INFO("Shell mode detected - HUD disabled (window-space layers not supported in VK IPC)");
    } else if (!hudOk) {
        LOG_WARN("HUD renderer init failed - HUD will not be displayed");
    }

    // Create HUD swapchain for window-space layer submission
    std::vector<XrSwapchainImageVulkanKHR> hudSwapImages;
    if (hudOk) {
        if (CreateHudSwapchain(xr, hudWidth, hudHeight)) {
            uint32_t count = xr.hudSwapchain.imageCount;
            hudSwapImages.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
            xrEnumerateSwapchainImages(xr.hudSwapchain.swapchain, count, &count,
                (XrSwapchainImageBaseHeader*)hudSwapImages.data());
            LOG_INFO("HUD swapchain: enumerated %u Vulkan images", count);
        } else {
            LOG_WARN("HUD swapchain creation failed - HUD will not be displayed");
            hudOk = false;
        }
    }

    // Create Vulkan staging buffer (host-visible, persistently mapped) for HUD pixel upload
    VkBuffer hudStagingBuffer = VK_NULL_HANDLE;
    VkDeviceMemory hudStagingMemory = VK_NULL_HANDLE;
    void* hudStagingMapped = nullptr;

    if (hudOk) {
        // Staging buffer
        VkBufferCreateInfo bufInfo = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bufInfo.size = (VkDeviceSize)hudWidth * hudHeight * 4;
        bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

        if (vkCreateBuffer(vkDevice, &bufInfo, nullptr, &hudStagingBuffer) != VK_SUCCESS) {
            LOG_WARN("Failed to create HUD staging buffer");
            hudOk = false;
        }

        if (hudOk) {
            VkMemoryRequirements memReqs;
            vkGetBufferMemoryRequirements(vkDevice, hudStagingBuffer, &memReqs);

            VkPhysicalDeviceMemoryProperties memProps;
            vkGetPhysicalDeviceMemoryProperties(physDevice, &memProps);

            uint32_t memTypeIndex = UINT32_MAX;
            for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
                if ((memReqs.memoryTypeBits & (1 << i)) &&
                    (memProps.memoryTypes[i].propertyFlags &
                        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
                    memTypeIndex = i;
                    break;
                }
            }

            if (memTypeIndex == UINT32_MAX) {
                LOG_WARN("No suitable memory type for HUD staging buffer");
                hudOk = false;
            } else {
                VkMemoryAllocateInfo allocInfo = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
                allocInfo.allocationSize = memReqs.size;
                allocInfo.memoryTypeIndex = memTypeIndex;
                vkAllocateMemory(vkDevice, &allocInfo, nullptr, &hudStagingMemory);
                vkBindBufferMemory(vkDevice, hudStagingBuffer, hudStagingMemory, 0);
                vkMapMemory(vkDevice, hudStagingMemory, 0, bufInfo.size, 0, &hudStagingMapped);
            }
        }

        if (hudOk) {
            LOG_INFO("HUD Vulkan resources created (%ux%u)", hudWidth, hudHeight);
        }
    }

    ShowWindow(hwnd, nCmdShow);
    if (g_weavePattern.active() && !g_fullscreen) ToggleFullscreen(hwnd); // the pattern fills the panel
    UpdateWindow(hwnd);

    LOG_INFO("");
    LOG_INFO("=== Entering main loop ===");
    LOG_INFO("Controls: WASD=Fly, QE=Up/Down, Mouse=Look, Space/DblClick=Reset, V=Mode, SHIFT+TAB=HUD, F11=Fullscreen, ESC=Quit");
    LOG_INFO("");

    // Set virtual display height (app units). 0.24 = 4x the 0.06m cube height.
    g_inputState.viewParams.virtualDisplayHeight = 0.24f;
    g_inputState.initialVirtualDisplayHeight = g_inputState.viewParams.virtualDisplayHeight; // SPACE-reset target
    g_inputState.renderingModeCount = xr.renderingModeCount;

    std::thread renderThread(RenderThreadFunc, hwnd, &xr, &vkRenderer,
        hudOk ? &hudRenderer : nullptr, hudWidth, hudHeight,
        hudStagingBuffer, hudStagingMapped,
        hudOk ? &hudSwapImages : nullptr);

    MSG msg = {};
    while (GetMessage(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    g_running.store(false);
    LOG_INFO("Main thread: waiting for render thread...");
    renderThread.join();
    LOG_INFO("Main thread: render thread joined");

    LOG_INFO("");
    LOG_INFO("=== Shutting down ===");

    // Drain in-flight ring frames before freeing anything they may reference.
    vkRenderer.ring.waitAll();
    if (hudStagingBuffer != VK_NULL_HANDLE) {
        vkUnmapMemory(vkDevice, hudStagingMemory);
        vkDestroyBuffer(vkDevice, hudStagingBuffer, nullptr);
    }
    if (hudStagingMemory != VK_NULL_HANDLE) vkFreeMemory(vkDevice, hudStagingMemory, nullptr);
    if (hudOk) CleanupHudRenderer(hudRenderer);

    CleanupVkRenderer(vkRenderer);
    g_xr = nullptr;
    CleanupOpenXR(xr);
    vkDestroyDevice(vkDevice, nullptr);
    vkDestroyInstance(vkInstance, nullptr);

    DestroyWindow(hwnd);
    UnregisterClass(WINDOW_CLASS, hInstance);

    LOG_INFO("Application shutdown complete");
    ShutdownLogging();

    return 0;
}
