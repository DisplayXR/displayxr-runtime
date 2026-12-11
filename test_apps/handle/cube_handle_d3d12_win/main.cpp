// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  SR Cube OpenXR Ext D3D12 - OpenXR with XR_DXR_win32_window_binding (D3D12)
 *
 * D3D12 port of cube_handle_d3d11 with window-space HUD overlay.
 */

#define WIN32_LEAN_AND_MEAN
#define UNICODE
#define _UNICODE
#include <windows.h>

#include "atlas_capture.h"
#include "d3d12_renderer.h"
#include "dxr_view_config.h"
#include "hud_renderer.h"
#include "input_handler.h"
#include "logging.h"
#include "projection_depth.h"
#include "stereo_photo_test.h" // XR_DXR_cursor_depth v7 test content (ADR-046 Amendment 3)
#include "weave_pattern_test.h" // tools/weave_qa: side-by-side test patterns, one half per view
#include "text_overlay.h"
#include "tracking_loss_director.h" // MANUAL eye-tracking demo (T + L)
#include "dxr_mode_tracking.h" // does the ACTIVE rendering mode track the viewer?
#include "xr_session.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <wrl/client.h>

using namespace DirectX;
using Microsoft::WRL::ComPtr;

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

static const char* APP_NAME = "cube_handle_d3d12_win";

// HUD overlay: WIDTH_FRACTION anchors how wide the HUD appears on screen.
// D3D12 swapchains are imported into the Vulkan native compositor via shared handles.
// Non-power-of-2 dimensions cause a size mismatch between D3D12 and Vulkan memory layouts
// (nvidia bug - see comp_d3d12_client.cpp). Use power-of-2 to avoid this.
static const uint32_t HUD_PIXEL_WIDTH = 512;
static const uint32_t HUD_PIXEL_HEIGHT = 560;
static const float HUD_WIDTH_FRACTION = 0.30f;

static const wchar_t* WINDOW_CLASS = L"SRCubeOpenXRExtD3D12Class";
static const wchar_t* WINDOW_TITLE = L"D3D12 Cube \u2014 D3D12 Native Compositor (External Window)";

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
static UINT g_windowWidth = 1280;
static UINT g_windowHeight = 720;
// XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B): true exactly while the
// runtime reports willDraw - the runtime draws the cursor, so the OS cursor is
// hidden over the client area. Written by the render thread, read by the
// window thread (WM_SETCURSOR); a flip is pushed to the window thread with
// kCursorVisMsg so it takes effect without waiting for a mouse move.
static std::atomic<bool> g_hideOsCursor{false};
static constexpr UINT kCursorVisMsg = WM_APP + 0x2C5;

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

// #439 Phase 3 — handle + mask + Local2D layer modes (§8 cases 2/3/4), D3D12 leg.
// DXR_LOCAL2D_PANEL=1  — submit a Local2D panel layer (case 3: layer-only,
//                        IMPLICIT mask from the panel rect, zero mask calls).
// DXR_LOCAL2D_MASK=1   — additionally create + submit an explicit Tier-2 mask
//                        with 3D island rects (case 2: handle + mask + layer —
//                        islands weave, panel crisp, desktop where neither
//                        covers).
// DXR_LOCAL2D_PANEL2=1 — additionally submit a second, overlapping panel with
//                        XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT (case 4:
//                        list-order stacking + alpha fringing).
static bool g_l2dPanel = false;
static bool g_l2dMask = false;
// #2342: DXR_LOCAL2D_MASK=3 additionally acquires the Tier-3 render target and
// draws one app-authored stroke into it (a 3D bar down the left edge, outside
// both rect islands) — the authored mask that has to reach the compositor as a
// PLANE, mirroring cube_handle_d3d11_win's #918 review F1 mode.
static bool g_l2dMaskTier3 = false;
static bool g_l2dPanel2 = false;

/*!
 * #2342: the Tier-3 stroke, D3D12 flavour (XrLocal3DZoneRenderTargetD3D12DXR).
 * The runtime hands the R8 resource in RENDER_TARGET; the app makes its own
 * RTV, clears a bar to M=1 on its own queue, and submits after (same-queue
 * order is the contract). One-off at activation, so a fence wait here is fine.
 */
static void DrawTier3StrokeD3D12(ID3D12Device *dev, ID3D12CommandQueue *queue) {
  if (g_zone.pfnAcquire == nullptr) {
    LOG_ERROR("[mask] Tier-3 requested but xrAcquireLocal3DZoneRenderTargetDXR "
              "is unavailable");
    return;
  }
  XrLocal3DZoneRenderTargetD3D12DXR rtb = {
      (XrStructureType)XR_TYPE_LOCAL_3D_ZONE_RENDER_TARGET_D3D12_DXR};
  XrResult ar = g_zone.pfnAcquire(g_zone.mask, (void *)&rtb);
  if (XR_FAILED(ar) || rtb.resource == nullptr) {
    LOG_ERROR("[mask] xrAcquireLocal3DZoneRenderTargetDXR failed (0x%x)",
              (unsigned)ar);
    return;
  }
  ComPtr<ID3D12DescriptorHeap> heap;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {};
  hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
  hd.NumDescriptors = 1;
  ComPtr<ID3D12CommandAllocator> alloc;
  ComPtr<ID3D12GraphicsCommandList> list;
  ComPtr<ID3D12Fence> fence;
  if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))) ||
      FAILED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                         IID_PPV_ARGS(&alloc))) ||
      FAILED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                    alloc.Get(), nullptr,
                                    IID_PPV_ARGS(&list))) ||
      FAILED(
          dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
    LOG_ERROR("[mask] Tier-3 stroke: D3D12 object creation failed");
    return;
  }
  D3D12_RENDER_TARGET_VIEW_DESC rd = {};
  rd.Format = DXGI_FORMAT_R8_UNORM;
  rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
  D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
  dev->CreateRenderTargetView((ID3D12Resource *)rtb.resource, &rd, rtv);
  const float m3d[4] = {1.0f, 0.0f, 0.0f, 0.0f};
  D3D12_RECT bar = {(LONG)(rtb.width / 16), (LONG)(rtb.height / 3),
                    (LONG)(rtb.width / 8), (LONG)(rtb.height * 2 / 3)};
  list->ClearRenderTargetView(rtv, m3d, 1, &bar);
  list->Close();
  ID3D12CommandList *lists[] = {list.Get()};
  queue->ExecuteCommandLists(1, lists);
  queue->Signal(fence.Get(), 1);
  HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (ev != nullptr) {
    fence->SetEventOnCompletion(1, ev);
    WaitForSingleObject(ev, 2000);
    CloseHandle(ev);
  }
  LOG_INFO("[mask] Tier-3 stroke drawn into the %ux%u authored mask (bar "
           "%ld,%ld %ldx%ld)",
           rtb.width, rtb.height, bar.left, bar.top, bar.right - bar.left,
           bar.bottom - bar.top);
}
// #491 part 3 — 2D-under backdrop (0=off, 2=opaque, 3=semi-transparent).
static int g_l2dBackdropVariant = 0;
static bool g_l2dActive = false; // set once panels (+ optional mask) are live
static long g_l2dFrameCounter = 0;
// DXR_LOCAL2D_ACTIVATION_FRAME=N overrides (#2317 P2a: a mid-session move of
// the hub off DIRECT ingress, after N projection-only frames).
static long g_l2dActivationFrame = 10;

struct L2DPanel {
    XrSwapchain swapchain = XR_NULL_HANDLE;
    uint32_t w = 0, h = 0;
};
static L2DPanel g_panel1, g_panel2, g_backdrop;
static XrRect2Di g_backdropRect;
static XrRect2Di g_panel1Rect, g_panel2Rect;

// XR_DXR_view_rig (#396 W7 dogfood): the app chains XrDisplayRigDXR on every
// xrLocateViews and consumes the runtime's render-ready XrView{pose, fov}
// directly — the per-frame Kooima generation is deleted; only clip policy
// stays app-side. Per-view staging container (matrices column-major):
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
// convert_projection_gl_to_zero_to_one() for D3D.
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

    case WM_SETCURSOR:
        // XR_DXR_cursor_depth v5: while the runtime draws the depth cursor,
        // the OS cursor is hidden over the client area; everywhere else (title
        // bar, borders) and whenever willDraw is false, the default handling
        // shows the class cursor.
        if (g_hideOsCursor.load() && LOWORD(lParam) == HTCLIENT) {
            SetCursor(nullptr);
            return TRUE;
        }
        break;

    case kCursorVisMsg: {
        // Render thread: willDraw flipped. Apply now if the pointer is over
        // the client area (SetCursor is per-thread input state, so it must
        // run on this, the window's, thread).
        POINT p;
        RECT rc;
        if (GetCursorPos(&p) && ScreenToClient(hwnd, &p) && GetClientRect(hwnd, &rc) && PtInRect(&rc, p)) {
            SetCursor(g_hideOsCursor.load() ? nullptr : LoadCursor(nullptr, IDC_ARROW));
        }
        return 0;
    }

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

// DISPLAYXR_TRANSPARENT_BG=1 → cube clears RGBA(0,0,0,0), window uses
// WS_EX_NOREDIRECTIONBITMAP + null brush so DComp can show the desktop
// through the cube's transparent regions. Mirrors cube_handle_vk_win and
// cube_handle_d3d11_win.
static bool TransparentBackgroundEnabled() {
    static const bool e = []() {
        const char *v = getenv("DISPLAYXR_TRANSPARENT_BG");
        return v != nullptr && *v != '\0' && *v != '0';
    }();
    return e;
}

static HWND CreateAppWindow(HINSTANCE hInstance, int width, int height) {
    const bool transparent = TransparentBackgroundEnabled();
    LOG_INFO("Creating application window (%dx%d, transparent=%d)", width, height, transparent);

    WNDCLASSEX wc = {};
    wc.cbSize = sizeof(WNDCLASSEX);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = WindowProc;
    wc.hInstance = hInstance;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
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

// #439 Phase 3 — create a window-anchored Local2D panel swapchain and fill it
// once (static content: acquire/fill/release once; the layer references the
// released image every frame). D3D12 fill = an UPLOAD-heap staging buffer copied
// into the swapchain image via a one-shot DIRECT command list (the same pattern
// the HUD path uses), leaving the image in RENDER_TARGET (the swapchain's
// created/contract state — the runtime's flatten samples it as RENDER_TARGET).
//  variant 0 — crispness panel: opaque fine 8-px checker core with a 24-px
//              half-transparent green border (PREMULTIPLIED bytes), so the
//              border resolves against the desktop where M=0.
//  variant 1 — stacking/alpha panel: UNPREMULTIPLIED orange at a=128 with
//              opaque white diagonal stripes; submitted with
//              XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT (fringing check
//              for the SrcAlpha flatten path).
static bool CreateAndFillL2DPanel(XrSessionManager& xr, ID3D12Device* device, ID3D12CommandQueue* queue,
                                  uint32_t w, uint32_t h, int variant, L2DPanel& out) {
    if (w == 0 || h == 0 || device == nullptr || queue == nullptr) {
        return false;
    }

    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sci.format = PickPanelFormat(xr.session, (int64_t)DXGI_FORMAT_B8G8R8A8_UNORM_SRGB, (int64_t)DXGI_FORMAT_B8G8R8A8_UNORM);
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
    std::vector<XrSwapchainImageD3D12KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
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

    // Build the BGRA8 content (same probe imagery as the D3D11 leg).
    size_t srcStride = (size_t)w * 4;
    std::vector<uint8_t> buf(srcStride * h);
    const uint32_t border = 24;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t* row = buf.data() + (size_t)y * srcStride;
        for (uint32_t x = 0; x < w; x++) {
            uint8_t* px = row + (size_t)x * 4; // B,G,R,A
            if (variant == 2) {
                // #491 part 3 backdrop (opaque): coarse cyan/blue checker.
                bool check = (((x / 32) + (y / 32)) & 1) != 0;
                px[0] = check ? 200 : 90; px[1] = check ? 120 : 40; px[2] = 0; px[3] = 255;
            } else if (variant == 3) {
                // #491 part 3 backdrop (semi-transparent ~50%, PREMULTIPLIED).
                bool check = (((x / 32) + (y / 32)) & 1) != 0;
                if (check) { px[0] = 110; px[1] = 0; px[2] = 110; px[3] = 128; }
                else       { px[0] = 0; px[1] = 90; px[2] = 90; px[3] = 128; }
            } else if (variant == 0) {
                bool inBorder = (x < border || y < border || x >= w - border || y >= h - border);
                if (inBorder) {
                    px[0] = 0; px[1] = 128; px[2] = 0; px[3] = 128; // half-transparent green, premultiplied
                } else {
                    bool check = (((x / 8) + (y / 8)) & 1) != 0;
                    uint8_t v = check ? 235 : 40;
                    px[0] = v; px[1] = v; px[2] = v; px[3] = 255; // opaque fine checker
                }
            } else {
                bool stripe = (((x + y) / 16) & 1) != 0;
                if (stripe) {
                    px[0] = 255; px[1] = 255; px[2] = 255; px[3] = 255; // opaque white stripes
                } else {
                    px[0] = 0; px[1] = 165; px[2] = 255; px[3] = 128; // UNPREMULTIPLIED orange a=128
                }
            }
        }
    }

    // Upload buffer (256-byte-aligned rows per the D3D12 placed-footprint rule).
    const uint32_t alignedRowPitch =
        (uint32_t)((srcStride + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(size_t)(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1));
    const uint64_t uploadSize = (uint64_t)alignedRowPitch * h;

    D3D12_HEAP_PROPERTIES uploadHeap = {};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC ubDesc = {};
    ubDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    ubDesc.Width = uploadSize;
    ubDesc.Height = 1;
    ubDesc.DepthOrArraySize = 1;
    ubDesc.MipLevels = 1;
    ubDesc.Format = DXGI_FORMAT_UNKNOWN;
    ubDesc.SampleDesc.Count = 1;
    ubDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    Microsoft::WRL::ComPtr<ID3D12Resource> upload;
    if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &ubDesc,
                                               D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                               IID_PPV_ARGS(&upload)))) {
        LOG_ERROR("Local2D panel: upload buffer create failed");
        return false;
    }
    uint8_t* mapped = nullptr;
    D3D12_RANGE noRead = {0, 0};
    if (FAILED(upload->Map(0, &noRead, (void**)&mapped))) {
        LOG_ERROR("Local2D panel: upload buffer map failed");
        return false;
    }
    for (uint32_t y = 0; y < h; y++) {
        memcpy(mapped + (size_t)y * alignedRowPitch, buf.data() + (size_t)y * srcStride, srcStride);
    }
    upload->Unmap(0, nullptr);

    // One-shot DIRECT command list: RENDER_TARGET -> COPY_DEST, copy, -> RENDER_TARGET.
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> alloc;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cl;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr,
                                         IID_PPV_ARGS(&cl))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        LOG_ERROR("Local2D panel: command objects create failed");
        return false;
    }

    ID3D12Resource* tex = imgs[idx].texture;
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = tex;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    cl->ResourceBarrier(1, &barrier);

    D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
    srcLoc.pResource = upload.Get();
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    srcLoc.PlacedFootprint.Offset = 0;
    srcLoc.PlacedFootprint.Footprint.Format = (DXGI_FORMAT)sci.format;
    srcLoc.PlacedFootprint.Footprint.Width = w;
    srcLoc.PlacedFootprint.Footprint.Height = h;
    srcLoc.PlacedFootprint.Footprint.Depth = 1;
    srcLoc.PlacedFootprint.Footprint.RowPitch = alignedRowPitch;
    D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
    dstLoc.pResource = tex;
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstLoc.SubresourceIndex = 0;
    cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    cl->ResourceBarrier(1, &barrier);
    cl->Close();

    ID3D12CommandList* lists[] = {cl.Get()};
    queue->ExecuteCommandLists(1, lists);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    queue->Signal(fence.Get(), 1);
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, INFINITE);
    }
    CloseHandle(ev);

    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(out.swapchain, &ri);
    return true;
}

// ============================================================================
// XR_DXR_cursor_depth (ADR-046) — reference adoption, spec v5 (Amendment 2 B).
//
// Mirrors cube_handle_metal_macos. The app owns the depth: each frame it
// hit-tests the cube under the cursor FOOTPRINT (rays from the outer views of
// the previous locate through a ring of points around the hotspot) and hands
// the nearest hit to xrLocateViews in an XrCursorDepthHintDXR.
//
//   DISPLAYXR_CURSOR_DEPTH=0              opt out (extension not enabled)
//   DISPLAYXR_CURSOR_DEPTH_DRAW=runtime   (default, needs spec v5) chain
//                                         XrCursorDepthDrawInfoDXR: the RUNTIME
//                                         draws the cursor into every view
//                                         before weaving; the OS cursor is
//                                         hidden exactly while willDraw.
//   DISPLAYXR_CURSOR_DEPTH_DRAW=app       hint + placement only. This D3D12
//                                         reference does NOT draw an in-app
//                                         crosshair (the Metal app does): it
//                                         keeps the OS cursor and logs the
//                                         placement — the runtime-drawn path is
//                                         what this app verifies.
//   DISPLAYXR_CURSOR_DEPTH_SPRITE=custom  hand the runtime our own sprite (a
//                                         64x64 cyan ring + centre dot, 1 cm)
//                                         instead of its default look (the OS
//                                         cursor's shape and size).
//   DISPLAYXR_CURSOR_DEPTH_UV=u,v         scripted cursor (canvas-normalised,
//                                         origin top-left) for headless checks.
// ============================================================================

static const float kCursorCubeSize = 0.06f;   // RenderScene's default cube edge
static const float kCursorCubeHeight = 0.03f; // RenderScene(..., cubeHeight = 0.03f)
static const float kCursorHeight = 0.04f;     // hint footprint, fraction of canvas height

static bool g_cursorRuntimeDraw = false;
// XR_DXR_cursor_depth v7 (ADR-046 Amendment 3), as in cube_handle_metal_macos:
//   DISPLAYXR_CURSOR_DEPTH_SOURCE=measured  show a synthetic stereo PHOTO
//                                         (test_apps/common/stereo_photo_test.h)
//                                         instead of the cube and let the runtime
//                                         block-match the views under the cursor
//                                         (no hit test, no depth). Needs spec v7.
//   DISPLAYXR_STEREO_PHOTO=1              the photo without the measured source
//                                         (a cost baseline).
static bool g_cursorMeasured = false;
static bool g_stereoPhoto = false;
static bool g_cursorCustomSprite = false;
static XrSwapchain g_cursorSprite = XR_NULL_HANDLE;

// The stereo photo: one upload buffer per view, filled once per view size, and
// copied into the view's region of the swapchain image (CopyTextureRegion). It
// follows RenderScene's state contract: the image is COMMON between passes.
static struct {
    uint32_t w = 0, h = 0;
    int eyes = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    ComPtr<ID3D12Resource> upload[8];
} g_photoCache;

static bool StereoPhotoWriteView(D3D12Renderer& r, ID3D12Resource* target, int eye, int eyes, uint32_t x,
                                 uint32_t y, uint32_t w, uint32_t h)
{
    const D3D12_RESOURCE_DESC desc = target->GetDesc();
    bool bgra;
    switch (desc.Format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: bgra = true; break;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: bgra = false; break;
    default: {
        static bool warned = false;
        if (!warned) {
            warned = true;
            LOG_WARN("stereo photo: swapchain format %d is not 8-bit RGBA/BGRA - drawing the cube instead",
                     (int)desc.Format);
        }
        return false;
    }
    }
    if (eye < 0 || eye >= 8 || w == 0 || h == 0 || x + w > desc.Width || y + h > desc.Height) return false;
    if (g_photoCache.w != w || g_photoCache.h != h || g_photoCache.eyes != eyes || g_photoCache.format != desc.Format) {
        g_photoCache.w = w;
        g_photoCache.h = h;
        g_photoCache.eyes = eyes;
        g_photoCache.format = desc.Format;
        for (int e = 0; e < 8; e++) g_photoCache.upload[e].Reset();
        D3D12_RESOURCE_DESC view = desc;
        view.Width = w;
        view.Height = h;
        view.DepthOrArraySize = 1;
        view.MipLevels = 1;
        UINT rows = 0;
        UINT64 rowSize = 0, total = 0;
        r.device->GetCopyableFootprints(&view, 0, 1, 0, &g_photoCache.footprint, &rows, &rowSize, &total);
        LOG_INFO("stereo photo: %d views of %ux%u (foreground +%.1f px crossed, ground %.1f px, stripes %.1f px)",
                 eyes, w, h, dxr_test::kPhotoForegroundD * w, dxr_test::kPhotoGroundD * w,
                 dxr_test::kPhotoStripesD * w);
    }
    ComPtr<ID3D12Resource>& up = g_photoCache.upload[eye];
    if (!up) {
        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp = g_photoCache.footprint;
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buf = {};
        buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf.Width = (UINT64)fp.Footprint.RowPitch * h;
        buf.Height = 1;
        buf.DepthOrArraySize = 1;
        buf.MipLevels = 1;
        buf.SampleDesc.Count = 1;
        buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(r.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buf,
                                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(&up)))) {
            LOG_ERROR("stereo photo: upload buffer creation failed (view %d)", eye);
            return false;
        }
        std::vector<uint8_t> px;
        dxr_test::PhotoFill(eye, eyes, w, w, h, bgra, px);
        uint8_t* mapped = nullptr;
        const D3D12_RANGE none = {0, 0};
        if (FAILED(up->Map(0, &none, reinterpret_cast<void**>(&mapped)))) {
            up.Reset();
            return false;
        }
        for (uint32_t row = 0; row < h; row++) {
            memcpy(mapped + (size_t)row * fp.Footprint.RowPitch, px.data() + (size_t)row * w * 4, (size_t)w * 4);
        }
        up->Unmap(0, nullptr);
    }

    if (FAILED(r.commandAllocator->Reset()) || FAILED(r.commandList->Reset(r.commandAllocator.Get(), nullptr))) {
        return false;
    }
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = target;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    r.commandList->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = target;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0;
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = up.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = g_photoCache.footprint;
    r.commandList->CopyTextureRegion(&dst, x, y, 0, &src, nullptr);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    r.commandList->ResourceBarrier(1, &barrier);
    if (FAILED(r.commandList->Close())) return false;
    ID3D12CommandList* lists[] = {r.commandList.Get()};
    r.commandQueue->ExecuteCommandLists(1, lists);
    r.fenceValue++;
    r.commandQueue->Signal(r.fence.Get(), r.fenceValue);
    if (r.fence->GetCompletedValue() < r.fenceValue) {
        r.fence->SetEventOnCompletion(r.fenceValue, r.fenceEvent);
        WaitForSingleObject(r.fenceEvent, INFINITE);
    }
    return true;
}

// tools/weave_qa (DISPLAYXR_WEAVE_PATTERN): side-by-side test images, the left half in
// view 0 and the right half in view 1, full screen, with no cube or HUD, so a stereo camera
// in front of the panel can measure the weave (test_apps/common/weave_pattern_test.h).
// Same upload path as the stereo photo: one upload buffer per pattern half, refilled only
// when the shown image (or the view size) changes, copied into the view's rect. The image
// is COMMON between passes (RenderScene's state contract).
static dxr_test::WeavePattern g_weavePattern;
static struct {
    uint32_t w = 0, h = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
    ComPtr<ID3D12Resource> upload[2];
    int image[2] = {-1, -1};
} g_patternCache;

static bool WeavePatternWriteView(D3D12Renderer& r, ID3D12Resource* target, int eye, uint32_t x, uint32_t y,
                                  uint32_t w, uint32_t h)
{
    const D3D12_RESOURCE_DESC desc = target->GetDesc();
    bool bgra;
    switch (desc.Format) {
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS: bgra = true; break;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS: bgra = false; break;
    default: {
        static bool warned = false;
        if (!warned) {
            warned = true;
            LOG_ERROR("weave pattern: swapchain format %d is not 8-bit RGBA/BGRA - cannot show the pattern",
                      (int)desc.Format);
        }
        return false;
    }
    }
    if (eye < 0 || w == 0 || h == 0 || x + w > desc.Width || y + h > desc.Height) return false;
    const int e = eye == 0 ? 0 : 1; // two halves; any further view gets the right one (as view() does)
    static int logged = -1;
    const int shown = g_weavePattern.latch(eye); // one image per frame for every view
    if (shown != logged && eye == 0) {
        logged = shown;
        LOG_INFO("weave pattern: showing %s in %ux%u per view (format %d)",
                 g_weavePattern.images[shown].path.c_str(), w, h, (int)desc.Format);
    }
    if (g_patternCache.w != w || g_patternCache.h != h || g_patternCache.format != desc.Format) {
        g_patternCache.w = w;
        g_patternCache.h = h;
        g_patternCache.format = desc.Format;
        // Every copy below is waited for before returning, so the old buffers are idle.
        g_patternCache.upload[0].Reset();
        g_patternCache.upload[1].Reset();
        D3D12_RESOURCE_DESC view = desc;
        view.Width = w;
        view.Height = h;
        view.DepthOrArraySize = 1;
        view.MipLevels = 1;
        UINT rows = 0;
        UINT64 rowSize = 0, total = 0;
        r.device->GetCopyableFootprints(&view, 0, 1, 0, &g_patternCache.footprint, &rows, &rowSize, &total);
    }
    const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp = g_patternCache.footprint;
    ComPtr<ID3D12Resource>& up = g_patternCache.upload[e];
    if (!up) {
        D3D12_HEAP_PROPERTIES heap = {};
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC buf = {};
        buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buf.Width = (UINT64)fp.Footprint.RowPitch * h;
        buf.Height = 1;
        buf.DepthOrArraySize = 1;
        buf.MipLevels = 1;
        buf.SampleDesc.Count = 1;
        buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(r.device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buf,
                                                     D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                     IID_PPV_ARGS(&up)))) {
            LOG_ERROR("weave pattern: upload buffer creation failed (view %d)", e);
            return false;
        }
        g_patternCache.image[e] = -1;
    }
    if (g_patternCache.image[e] != shown) {
        const std::vector<uint8_t>& px = g_weavePattern.view(e, w, h, bgra);
        uint8_t* mapped = nullptr;
        const D3D12_RANGE none = {0, 0};
        if (FAILED(up->Map(0, &none, reinterpret_cast<void**>(&mapped)))) return false;
        for (uint32_t row = 0; row < h; row++) {
            memcpy(mapped + (size_t)row * fp.Footprint.RowPitch, px.data() + (size_t)row * w * 4, (size_t)w * 4);
        }
        up->Unmap(0, nullptr);
        // The image view() resampled: the frame's latched one, = `shown`.
        g_patternCache.image[e] = g_weavePattern.cache[e].image;
    }

    if (FAILED(r.commandAllocator->Reset()) || FAILED(r.commandList->Reset(r.commandAllocator.Get(), nullptr))) {
        return false;
    }
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = target;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    r.commandList->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION dst = {};
    dst.pResource = target;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.SubresourceIndex = 0; // this app's swapchain is tiled (one array layer)
    D3D12_TEXTURE_COPY_LOCATION src = {};
    src.pResource = up.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = fp;
    r.commandList->CopyTextureRegion(&dst, x, y, 0, &src, nullptr);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    r.commandList->ResourceBarrier(1, &barrier);
    if (FAILED(r.commandList->Close())) return false;
    ID3D12CommandList* lists[] = {r.commandList.Get()};
    r.commandQueue->ExecuteCommandLists(1, lists);
    r.fenceValue++;
    r.commandQueue->Signal(r.fence.Get(), r.fenceValue);
    if (r.fence->GetCompletedValue() < r.fenceValue) {
        r.fence->SetEventOnCompletion(r.fenceValue, r.fenceEvent);
        WaitForSingleObject(r.fenceEvent, INFINITE);
    }
    return true;
}

static void CursorQuatRotate(const XrQuaternionf& q, float vx, float vy, float vz, XrVector3f& out)
{
    // v' = v + 2w (q x v) + 2 q x (q x v)
    const float tx = 2.0f * (q.y * vz - q.z * vy);
    const float ty = 2.0f * (q.z * vx - q.x * vz);
    const float tz = 2.0f * (q.x * vy - q.y * vx);
    out.x = vx + q.w * tx + (q.y * tz - q.z * ty);
    out.y = vy + q.w * ty + (q.z * tx - q.x * tz);
    out.z = vz + q.w * tz + (q.x * ty - q.y * tx);
}

// Slab test against the cube as RenderScene places it: centred at
// (0, kCursorCubeHeight, 0), edge kCursorCubeSize, rotated `rot` about +Y
// (XMMatrixRotationY, row vectors: x' = c x + s z, z' = -s x + c z).
static bool CursorRayHitCube(const XrVector3f& o, const XrVector3f& d, float rot, float& tOut)
{
    const float c = cosf(rot), s = sinf(rot), h = kCursorCubeSize * 0.5f;
    // local = R^T (world - centre)
    const float ox = o.x, oy = o.y - kCursorCubeHeight, oz = o.z;
    const float lo[3] = {c * ox - s * oz, oy, s * ox + c * oz};
    const float ld[3] = {c * d.x - s * d.z, d.y, s * d.x + c * d.z};
    float t0 = 0.0f, t1 = 1e30f;
    for (int i = 0; i < 3; i++) {
        if (fabsf(ld[i]) < 1e-9f) {
            if (lo[i] < -h || lo[i] > h) return false;
            continue;
        }
        float ta = (-h - lo[i]) / ld[i], tb = (h - lo[i]) / ld[i];
        if (ta > tb) std::swap(ta, tb);
        if (ta > t0) t0 = ta;
        if (tb < t1) t1 = tb;
        if (t0 > t1) return false;
    }
    tOut = t0;
    return true;
}

// Ray from a located view through canvas point (u, v): Kooima frusta all
// frame the canvas, so (u, v) maps linearly onto the fov tangents.
static XrVector3f CursorViewRayDir(const XrView& view, float u, float v)
{
    const float tl = tanf(view.fov.angleLeft), tr = tanf(view.fov.angleRight);
    const float tu = tanf(view.fov.angleUp), td = tanf(view.fov.angleDown);
    XrVector3f d;
    CursorQuatRotate(view.pose.orientation, tl + u * (tr - tl), tu - v * (tu - td), -1.0f, d);
    return d;
}

// Nearest cube point (to the viewer) under the cursor footprint, using the
// outer views of the previous locate. Footprint = the sprite plus 50%.
static bool CursorFootprintHit(const std::vector<XrView>& views, uint32_t active, float u, float v,
                               float canvasAspect, float rot, XrVector3f& nearest)
{
    if (active < 2 || views.size() < active) return false;
    const XrView* outer[2] = {&views[0], &views[active - 1]};
    XrVector3f fwd;
    CursorQuatRotate(views[0].pose.orientation, 0.0f, 0.0f, -1.0f, fwd);
    const float r = 0.75f * kCursorHeight; // footprint radius, in canvas heights
    bool found = false;
    float best = 1e30f;
    for (int k = -1; k < 8; k++) {
        float su = u, sv = v;
        if (k >= 0) {
            const float a = (float)k * 0.78539816f;
            su += r * cosf(a) / canvasAspect;
            sv += r * sinf(a);
        }
        for (const XrView* view : outer) {
            const XrVector3f d = CursorViewRayDir(*view, su, sv);
            float t;
            if (!CursorRayHitCube(view->pose.position, d, rot, t)) continue;
            const XrVector3f p = {view->pose.position.x + d.x * t, view->pose.position.y + d.y * t,
                                  view->pose.position.z + d.z * t};
            const float depth = p.x * fwd.x + p.y * fwd.y + p.z * fwd.z; // smaller = nearer the viewer
            if (depth < best) {
                best = depth;
                nearest = p;
                found = true;
            }
        }
    }
    return found;
}

// The render thread owns willDraw; the window thread owns SetCursor. Flip the
// shared flag and nudge the window thread (WM_SETCURSOR keeps it that way on
// later mouse moves).
static void ApplyOsCursorVisibility(HWND hwnd, bool hide)
{
    if (g_hideOsCursor.load() == hide) return;
    g_hideOsCursor.store(hide);
    PostMessage(hwnd, kCursorVisMsg, 0, 0);
}

// DISPLAYXR_CURSOR_DEPTH_SPRITE=custom: a 64x64 cyan ring with a centre dot
// (hotspot = the centre), dark-edged so it reads over the white cube. Filled
// once (acquire / fill / release); the runtime samples the last released image
// every frame, as STRAIGHT alpha. _SRGB when offered: the bytes are
// display-referred.
static bool CreateCursorSprite(XrSessionManager& xr, ID3D12Device* device, ID3D12CommandQueue* queue)
{
    if (device == nullptr || queue == nullptr) return false;
    const uint32_t S = 64;
    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sci.format = PickPanelFormat(xr.session, (int64_t)DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
                                 (int64_t)DXGI_FORMAT_R8G8B8A8_UNORM);
    sci.sampleCount = 1;
    sci.width = S;
    sci.height = S;
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(xr.session, &sci, &g_cursorSprite))) {
        g_cursorSprite = XR_NULL_HANDLE;
        return false;
    }
    uint32_t n = 0;
    xrEnumerateSwapchainImages(g_cursorSprite, 0, &n, nullptr);
    std::vector<XrSwapchainImageD3D12KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
    if (n == 0 || XR_FAILED(xrEnumerateSwapchainImages(g_cursorSprite, n, &n,
                                                       (XrSwapchainImageBaseHeader*)imgs.data()))) {
        return false;
    }
    XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t idx = 0;
    if (XR_FAILED(xrAcquireSwapchainImage(g_cursorSprite, &ai, &idx))) {
        return false;
    }
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(g_cursorSprite, &wi);

    std::vector<uint8_t> buf((size_t)S * S * 4);
    auto cover = [](float d, float r0, float r1) { // 1 inside [r0, r1], 1-px soft edges
        const float a = (std::min)(d - r0 + 0.5f, r1 - d + 0.5f);
        return a <= 0.0f ? 0.0f : (a >= 1.0f ? 1.0f : a);
    };
    for (uint32_t y = 0; y < S; y++) {
        for (uint32_t x = 0; x < S; x++) {
            const float d = hypotf((float)x + 0.5f - S * 0.5f, (float)y + 0.5f - S * 0.5f);
            const float ring = (std::max)(cover(d, 21.0f, 27.0f), cover(d, 0.0f, 5.0f)); // cyan
            const float edge = (std::max)(cover(d, 19.5f, 28.5f), cover(d, 0.0f, 6.5f)); // dark rim
            uint8_t* px = &buf[((size_t)y * S + x) * 4];
            // RGBA, straight alpha: cyan where the ring is, near-black rim.
            px[0] = 0;
            px[1] = (uint8_t)(220.0f * ring);
            px[2] = (uint8_t)(255.0f * ring);
            px[3] = (uint8_t)(255.0f * (std::max)(ring, edge));
        }
    }
    // Upload buffer (256-byte-aligned rows per the D3D12 placed-footprint
    // rule), then one-shot DIRECT list on the app queue:
    // RENDER_TARGET -> COPY_DEST, copy, -> RENDER_TARGET (the state OpenXR
    // D3D12 requires at release), fence-waited before the release.
    const size_t srcStride = (size_t)S * 4;
    const uint32_t alignedRowPitch = (uint32_t)((srcStride + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) &
                                                ~(size_t)(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1));
    D3D12_HEAP_PROPERTIES uploadHeap = {};
    uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;
    D3D12_RESOURCE_DESC ubDesc = {};
    ubDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    ubDesc.Width = (uint64_t)alignedRowPitch * S;
    ubDesc.Height = 1;
    ubDesc.DepthOrArraySize = 1;
    ubDesc.MipLevels = 1;
    ubDesc.Format = DXGI_FORMAT_UNKNOWN;
    ubDesc.SampleDesc.Count = 1;
    ubDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> upload;
    if (FAILED(device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &ubDesc,
                                               D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)))) {
        LOG_ERROR("Cursor sprite: upload buffer create failed");
        return false;
    }
    uint8_t* mapped = nullptr;
    D3D12_RANGE noRead = {0, 0};
    if (FAILED(upload->Map(0, &noRead, (void**)&mapped))) {
        LOG_ERROR("Cursor sprite: upload buffer map failed");
        return false;
    }
    for (uint32_t y = 0; y < S; y++) {
        memcpy(mapped + (size_t)y * alignedRowPitch, buf.data() + (size_t)y * srcStride, srcStride);
    }
    upload->Unmap(0, nullptr);

    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> cl;
    ComPtr<ID3D12Fence> fence;
    if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))) ||
        FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&cl))) ||
        FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
        LOG_ERROR("Cursor sprite: command objects create failed");
        return false;
    }
    ID3D12Resource* tex = imgs[idx].texture;
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = tex;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
    cl->ResourceBarrier(1, &barrier);

    D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
    srcLoc.pResource = upload.Get();
    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    srcLoc.PlacedFootprint.Offset = 0;
    srcLoc.PlacedFootprint.Footprint.Format = (DXGI_FORMAT)sci.format;
    srcLoc.PlacedFootprint.Footprint.Width = S;
    srcLoc.PlacedFootprint.Footprint.Height = S;
    srcLoc.PlacedFootprint.Footprint.Depth = 1;
    srcLoc.PlacedFootprint.Footprint.RowPitch = alignedRowPitch;
    D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
    dstLoc.pResource = tex;
    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstLoc.SubresourceIndex = 0;
    cl->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    cl->ResourceBarrier(1, &barrier);
    cl->Close();

    ID3D12CommandList* lists[] = {cl.Get()};
    queue->ExecuteCommandLists(1, lists);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    queue->Signal(fence.Get(), 1);
    if (fence->GetCompletedValue() < 1) {
        fence->SetEventOnCompletion(1, ev);
        WaitForSingleObject(ev, INFINITE);
    }
    CloseHandle(ev);

    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(g_cursorSprite, &ri);
    LOG_INFO("Cursor sprite swapchain created: %ux%u (cyan ring, hotspot = centre, format %lld)", S, S,
             (long long)sci.format);
    return true;
}

static void RenderThreadFunc(
    HWND hwnd,
    XrSessionManager* xr,
    D3D12Renderer* renderer,
    std::vector<XrSwapchainImageD3D12KHR>* swapchainImages,
    int rtvBaseIndex,
    HudRenderer* hud,
    std::vector<XrSwapchainImageD3D12KHR>* hudSwapchainImages,
    ID3D12Resource* hudUploadBuffer,
    uint8_t* hudUploadMapped,
    uint32_t hudUploadRowPitch,
    ID3D12CommandAllocator* hudCmdAllocator,
    ID3D12GraphicsCommandList* hudCmdList,
    ID3D12Fence* hudFence,
    HANDLE hudFenceEvent)
{
    LOG_INFO("[RenderThread] Started");

    PerformanceStats perfStats = {};
    perfStats.lastTime = std::chrono::high_resolution_clock::now();
    UINT64 hudFenceValue = 0;

    while (g_running.load() && !xr->exitRequested) {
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

        // Cube spin speed is agent-settable via cube-d3d12__set_spin (#457)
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
            if (BeginFrame(*xr, frameState)) {
                // Stylus mode: sync + locate the pen at this frame's display time, in
                // the space the views are located in; RenderScene draws the list.
                if (g_stylusMode) {
                    dxr::StylusUpdate(g_stylus, xr->session, xr->localSpace, frameState.predictedDisplayTime, XR_NULL_HANDLE);
                    dxr::StylusBuildDraws(g_stylus, 1.0f, g_stylusDraws);
                    renderer->stylusDraws = &g_stylusDraws;
                }
                uint32_t modeViewCount = (xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount)
                    ? xr->renderingModeViewCounts[xr->currentModeIndex] : 2;
                uint32_t tileColumns = (xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount)
                    ? xr->renderingModeTileColumns[xr->currentModeIndex] : 2;
                uint32_t tileRows = (xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount)
                    ? xr->renderingModeTileRows[xr->currentModeIndex] : 1;
                bool monoMode = (xr->renderingModeCount > 0 && !xr->renderingModeDisplay3D[xr->currentModeIndex]);
                if (xr->renderingModeCount > 0 && xr->currentModeIndex < xr->renderingModeCount) {
                    xr->recommendedViewScaleX = xr->renderingModeScaleX[xr->currentModeIndex];
                    xr->recommendedViewScaleY = xr->renderingModeScaleY[xr->currentModeIndex];
                }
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
                std::vector<XrCompositionLayerProjectionView> projectionViews(
                    locatedCount, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
                bool rendered = false;
                bool hudSubmitted = false;

                if (frameState.shouldRender) {
                    if (LocateViews(*xr, frameState.predictedDisplayTime,
                        inputSnapshot.cameraPosX, inputSnapshot.cameraPosY, inputSnapshot.cameraPosZ,
                        inputSnapshot.yaw, inputSnapshot.pitch,
                        inputSnapshot.viewParams)) {

                        // Get raw view poses for projection views.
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

                        // Multi-screen M3 (ADR-041 + XR_DXR_display_info v22): how
                        // many located views are live this frame, and which of them
                        // belong to which display when the window spans displays —
                        // chained in front of whatever the rig probe put there.
                        XrViewActivityStateDXR viewActivity = {XR_TYPE_VIEW_ACTIVITY_STATE_DXR};
                        XrViewDisplayBindingDXR viewBindingStorage[4] = {};
                        XrViewDisplayBindingsDXR viewBindings = {XR_TYPE_VIEW_DISPLAY_BINDINGS_DXR};
                        viewBindings.bindingCapacityInput = 4;
                        viewBindings.bindings = viewBindingStorage;
                        viewBindings.next = viewState.next;
                        viewActivity.next = &viewBindings;
                        viewState.next = &viewActivity;

                        // XR_DXR_view_rig (#396 W7): drive the runtime display
                        // rig with the app's tunables — the runtime owns the
                        // window resolve and the Kooima math, and returns
                        // render-ready XrView{pose, fov}. Per-locate semantics:
                        // chain the rig on every consume locate.
                        const bool useAppProjection =
                            xr->hasDisplayInfoExt && xr->displayWidthM > 0.0f && g_hasViewRigExt;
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
                            displayRig.pose = rigPose;
                            displayRig.virtualDisplayHeight =
                                inputSnapshot.viewParams.virtualDisplayHeight / inputSnapshot.viewParams.scaleFactor;
                            displayRig.ipdFactor = inputSnapshot.viewParams.ipdFactor * g_lossDirector.Ipd();
                            displayRig.parallaxFactor = inputSnapshot.viewParams.parallaxFactor;
                            displayRig.perspectiveFactor = inputSnapshot.viewParams.perspectiveFactor;
                            locateInfo.next = &displayRig;
                        }
                        // XR_DXR_cursor_depth (ADR-046): hint from the previous
                        // locate's views (the hit test needs rays, the rays need
                        // views - one frame late, which the runtime's filter
                        // absorbs). Chained on THIS locate (the rig one whose
                        // views are submitted), in front of the rig struct.
                        static std::vector<XrView> cursorPrevViews;
                        static uint32_t cursorPrevActive = 0;
                        XrCursorDepthHintDXR cursorHint = {XR_TYPE_CURSOR_DEPTH_HINT_DXR};
                        XrCursorDepthPlacementDXR cursorPlacement = {XR_TYPE_CURSOR_DEPTH_PLACEMENT_DXR};
                        // Spec v5: "runtime, draw it" - with our sprite (hotspot =
                        // its centre, 1 cm tall) or the runtime's default look
                        // (XR_NULL_HANDLE: the OS cursor's shape and size).
                        XrCursorDepthDrawInfoDXR cursorDrawInfo = {XR_TYPE_CURSOR_DEPTH_DRAW_INFO_DXR};
                        cursorDrawInfo.image = g_cursorCustomSprite ? g_cursorSprite : XR_NULL_HANDLE;
                        cursorDrawInfo.hotSpot = {0.5f, 0.5f};
                        cursorDrawInfo.sizeMeters = g_cursorCustomSprite ? 0.01f : 0.0f;
                        cursorDrawInfo.visible = XR_TRUE;
                        XrCursorDepthDrawStateDXR cursorDrawState = {XR_TYPE_CURSOR_DEPTH_DRAW_STATE_DXR};
                        // Spec v7: the runtime measures the disparity under the
                        // cursor. It is looked up behind the hint, so it rides the
                        // hint's chain (ahead of the rig struct); the hit test's
                        // hasContent / nearestPoint are then ignored.
                        XrCursorDepthSourceDXR measuredSource = {XR_TYPE_CURSOR_DEPTH_SOURCE_DXR};
                        measuredSource.source = XR_CURSOR_DEPTH_SOURCE_MEASURED_DISPARITY_DXR;
                        bool cursorInCanvas = false;
                        if (g_hasCursorDepthExt && windowW > 0 && windowH > 0) {
                            float u = -1.0f, v = -1.0f;
                            POINT cp;
                            RECT crc;
                            if (GetCursorPos(&cp) && ScreenToClient(hwnd, &cp) && GetClientRect(hwnd, &crc) &&
                                crc.right > crc.left && crc.bottom > crc.top) {
                                u = (float)cp.x / (float)(crc.right - crc.left);
                                v = (float)cp.y / (float)(crc.bottom - crc.top);
                            }
                            // Scripted cursor for headless verification: DISPLAYXR_CURSOR_DEPTH_UV=u,v
                            static float fixedU = -1.0f, fixedV = -1.0f;
                            static bool fixedParsed = false;
                            if (!fixedParsed) {
                                fixedParsed = true;
                                const char* fx = getenv("DISPLAYXR_CURSOR_DEPTH_UV");
                                if (fx == nullptr || sscanf(fx, "%f,%f", &fixedU, &fixedV) != 2) fixedU = fixedV = -1.0f;
                            }
                            if (fixedU >= 0.0f) {
                                u = fixedU;
                                v = fixedV;
                            }
                            cursorInCanvas = u >= 0.0f && u <= 1.0f && v >= 0.0f && v <= 1.0f;
                            if (cursorInCanvas) {
                                cursorHint.cursorUV = {u, v};
                                cursorHint.cursorHeight = kCursorHeight;
                                XrVector3f hit = {0.0f, 0.0f, 0.0f};
                                cursorHint.hasContent =
                                    CursorFootprintHit(cursorPrevViews, cursorPrevActive, u, v,
                                                       (float)windowW / (float)windowH,
                                                       renderer->cubeRotation, hit)
                                        ? XR_TRUE
                                        : XR_FALSE;
                                cursorHint.nearestPoint = hit;
                                // Chain: locateInfo -> hint [-> draw info] [-> source] -> (rig struct).
                                const void* hintTail = locateInfo.next;
                                if (g_cursorMeasured) {
                                    measuredSource.next = hintTail;
                                    hintTail = &measuredSource;
                                }
                                if (g_cursorRuntimeDraw) {
                                    cursorDrawInfo.next = hintTail;
                                    hintTail = &cursorDrawInfo;
                                }
                                cursorHint.next = hintTail;
                                locateInfo.next = &cursorHint;
                            }
                            cursorPlacement.next = viewState.next;
                            viewState.next = &cursorPlacement;
                            if (g_cursorRuntimeDraw) {
                                cursorDrawState.next = viewState.next;
                                viewState.next = &cursorDrawState;
                            }
                        }

                        xrLocateViews(xr->session, &locateInfo, &viewState, 8, &viewCount, rawViews);

                        if (g_hasCursorDepthExt) {
                            cursorPrevViews.assign(rawViews, rawViews + (viewCount < 8 ? viewCount : 8));
                            cursorPrevActive = monoMode ? 1 : (modeViewCount < viewCount ? modeViewCount : viewCount);

                            // The app owns its window's OS cursor: hidden exactly
                            // while the runtime draws the depth cursor (willDraw -
                            // whenever it cannot draw, we keep the OS cursor). App
                            // mode keeps the OS cursor (no in-app crosshair here).
                            ApplyOsCursorVisibility(hwnd, g_cursorRuntimeDraw && cursorDrawState.willDraw == XR_TRUE);
                            static int willDrawLogged = 0;
                            if (g_cursorRuntimeDraw && willDrawLogged < 3 && cursorInCanvas) {
                                static int lastWillDraw = -1;
                                if ((int)cursorDrawState.willDraw != lastWillDraw) {
                                    lastWillDraw = (int)cursorDrawState.willDraw;
                                    willDrawLogged++;
                                    LOG_INFO("cursor_depth: runtime willDraw=%s (uv=%.3f,%.3f disparity=%.3f)",
                                             cursorDrawState.willDraw ? "TRUE" : "FALSE", cursorHint.cursorUV.x,
                                             cursorHint.cursorUV.y, cursorPlacement.disparity);
                                }
                            }
                            static int cursorLogged = 0;
                            if (cursorPlacement.isActive && cursorHint.hasContent && cursorLogged < 3) {
                                cursorLogged++;
                                LOG_INFO("cursor_depth: uv=(%.3f,%.3f) target=%.3f disparity=%.3f h=%.4f "
                                         "pos=(%.3f,%.3f,%.3f)",
                                         cursorHint.cursorUV.x, cursorHint.cursorUV.y, cursorPlacement.targetDisparity,
                                         cursorPlacement.disparity, cursorPlacement.height,
                                         cursorPlacement.pose.position.x, cursorPlacement.pose.position.y,
                                         cursorPlacement.pose.position.z);
                            }
                        }

                        // Multi-screen M3: with the window spanning displays the
                        // runtime hands out one view set per display; render ALL
                        // of them (the sum is activeViewCount), each set's local
                        // view j into tile j at that display's segment rect (placed
                        // below once the tile size is known). The D3D11 cube's
                        // logic, unchanged — a 2D mode routes too (one view
                        // per display, each framed for its part of the window).
                        const bool routedViews =
                            xr->viewConfigType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR &&
                            viewBindings.bindingCountOutput > 0 && viewBindings.bindingCountOutput <= 4;
                        if (routedViews) {
                            int routedEyes = 0;
                            for (uint32_t b = 0; b < viewBindings.bindingCountOutput; b++) {
                                const int end = (int)(viewBindingStorage[b].firstView + viewBindingStorage[b].viewCount);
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

                        // Compute render dims: mono uses full swapchain, stereo uses tile size
                        uint32_t renderW, renderH;
                        if (monoMode) {
                            renderW = windowW;
                            renderH = windowH;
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
                        // ZDP-anchored clip: near = ez - vH, far = ez + 1000·vH;
                        // ez = rig-local z of the view pose.
                        std::vector<RigView> stereoViews(eyeCount);
                        if (useAppProjection) {
                            const float rigVH =
                                inputSnapshot.viewParams.virtualDisplayHeight / inputSnapshot.viewParams.scaleFactor;
                            for (int i = 0; i < eyeCount; i++) {
                                const XrView& v = rawViews[(i < (int)viewCount) ? i : 0];
                                ViewMatrixFromXrPose(v.pose, stereoViews[i].view_matrix);
                                float ez = RigLocalEyeZ(rigPose, v.pose.position);
                                float nearZ = (ez - rigVH > 0.001f) ? (ez - rigVH) : 0.001f;
                                float farZ = ez + 1000.0f * rigVH;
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
                            // Center eye = average of all N views
                            XrVector3f center = {0.0f, 0.0f, 0.0f};
                            for (uint32_t v = 0; v < viewCount; v++) {
                                center.x += rawViews[v].pose.position.x;
                                center.y += rawViews[v].pose.position.y;
                                center.z += rawViews[v].pose.position.z;
                            }
                            if (viewCount > 0) {
                                center.x /= viewCount; center.y /= viewCount; center.z /= viewCount;
                            }
                            monoPose.position = center;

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

                        // Multi-screen M3: per-view placement under routing — the
                        // display's segment rect (window px) scaled into the tile,
                        // edges rounded independently so two segments sharing a
                        // seam share the tile column (the D3D11 cube does exactly
                        // this).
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

                        uint32_t imageIndex;
                        if (AcquireSwapchainImage(*xr, imageIndex)) {
                            ID3D12Resource* swapchainTexture = (*swapchainImages)[imageIndex].texture;
                            int rtvIdx = rtvBaseIndex + (int)imageIndex;

                            for (int eye = 0; eye < eyeCount; eye++) {
                                // Tile-aware viewport positioning
                                const bool placed = routedViews && eye < 8 && viewPlace[eye].set;
                                uint32_t tileX = monoMode ? 0 : (eye % tileColumns);
                                uint32_t tileY = monoMode ? 0 : (eye / tileColumns);
                                if (placed) {
                                    tileX = viewPlace[eye].tile % tileColumns;
                                    tileY = viewPlace[eye].tile / tileColumns;
                                }
                                uint32_t vpX = tileX * renderW;
                                uint32_t vpY = tileY * renderH;
                                uint32_t vpW = renderW;
                                uint32_t vpH = renderH;
                                if (placed) {
                                    // Multi-screen M3: this view's display segment inside its tile.
                                    vpX = (uint32_t)((int32_t)vpX + viewPlace[eye].x);
                                    vpY = (uint32_t)((int32_t)vpY + viewPlace[eye].y);
                                    vpW = viewPlace[eye].w;
                                    vpH = viewPlace[eye].h;
                                }

                                XMMATRIX viewMatrix, projMatrix;
                                if (useAppProjection) {
                                    int vi = monoOneView ? 0 : eye;
                                    viewMatrix = ColumnMajorToXMMatrix(stereoViews[vi].view_matrix);
                                    projMatrix = ColumnMajorToXMMatrix(stereoViews[vi].projection_matrix);
                                } else if (monoOneView) {
                                    viewMatrix = monoViewMatrix;
                                    projMatrix = monoProjMatrix;
                                } else {
                                    int si = eye < 2 ? eye : 0;
                                    viewMatrix = xr->viewMatrices[si];
                                    projMatrix = xr->projMatrices[si];
                                }

                                // Amendment 3 test content: the stereo photo in
                                // place of the cube (3D only; 2D keeps the cube).
                                const bool patternDrawn =
                                    // In 2D (mono) too: the pattern always fills the window.
                                    g_weavePattern.active() &&
                                    WeavePatternWriteView(*renderer, swapchainTexture, eye, vpX, vpY, vpW, vpH);
                                const bool photoDrawn = patternDrawn ||
                                    (g_stereoPhoto && !monoMode &&
                                    StereoPhotoWriteView(*renderer, swapchainTexture, eye, eyeCount, vpX, vpY, vpW, vpH));
                                if (!photoDrawn) {
                                    RenderScene(*renderer, swapchainTexture, rtvIdx,
                                        vpX, vpY,
                                        vpW, vpH,
                                        viewMatrix, projMatrix,
                                        useAppProjection ? 1.0f : inputSnapshot.viewParams.scaleFactor,
                                        eye == 0);  // clear only on first eye
                                }

                                projectionViews[eye].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
                                projectionViews[eye].subImage.swapchain = xr->swapchain.swapchain;
                                projectionViews[eye].subImage.imageRect.offset = {
                                    (int32_t)vpX, (int32_t)vpY};
                                projectionViews[eye].subImage.imageRect.extent = {
                                    (int32_t)vpW, (int32_t)vpH};
                                projectionViews[eye].subImage.imageArrayIndex = 0;
                                int rawIdx = (eye < (int)viewCount) ? eye : 0;
                                projectionViews[eye].pose = monoOneView ? monoPose : rawViews[rawIdx].pose;
                                projectionViews[eye].fov = useAppProjection ?
                                    stereoViews[monoOneView ? 0 : eye].fov :
                                    (monoOneView ? rawViews[0].fov : rawViews[rawIdx].fov);
                            }

                            // ADR-041: point the inactive tail
                            // [eyeCount, locatedCount) at view 0's subimage,
                            // keeping each view's own located pose/fov, so the
                            // layer is complete without rendering it.
                            DxrAliasInactiveViews(projectionViews.data(),
                                                  rawViews, locatedCount,
                                                  (uint32_t)eyeCount);

                            // 'I' key: snapshot the multi-view atlas. Skipped
                            // for mono (1×1) layouts. RenderScene leaves the
                            // texture in D3D12_RESOURCE_STATE_COMMON.
                            if (inputSnapshot.captureAtlasRequested) {
                                {
                                    std::lock_guard<std::mutex> lk(g_inputMutex);
                                    g_inputState.captureAtlasRequested = false;
                                }
                                dxr_capture::RequestRuntimeAtlasCapture(
                                    *xr, APP_NAME, tileColumns, tileRows, hwnd);
                            }

                            ReleaseSwapchainImage(*xr);
                        } else {
                            rendered = false;
                        }

                        // Render HUD to window-space layer swapchain
                        if (rendered && inputSnapshot.hudVisible && !g_weavePattern.active() && hud && xr->hasHudSwapchain &&
                            hudSwapchainImages) {
                            uint32_t hudImageIndex;
                            if (AcquireHudSwapchainImage(*xr, hudImageIndex)) {
                                std::wstring sessionText(xr->systemName, xr->systemName + strlen(xr->systemName));
                                sessionText += L"\nSession: ";
                                sessionText += FormatSessionState((int)xr->sessionState);
                                std::wstring modeText = xr->hasWin32WindowBindingExt ?
                                    L"XR_DXR_win32_window_binding: ACTIVE (D3D12)" :
                                    L"XR_DXR_win32_window_binding: NOT AVAILABLE (D3D12)";
                                uint32_t dispRenderW, dispRenderH;
                                if (monoMode) {
                                    dispRenderW = windowW;
                                    dispRenderH = windowH;
                                    if (dispRenderW > xr->swapchain.width) dispRenderW = xr->swapchain.width;
                                    if (dispRenderH > xr->swapchain.height) dispRenderH = xr->swapchain.height;
                                } else {
                                    dispRenderW = (uint32_t)(windowW * xr->recommendedViewScaleX);
                                    dispRenderH = (uint32_t)(windowH * xr->recommendedViewScaleY);
                                    if (dispRenderW > maxTileW) dispRenderW = maxTileW;
                                    if (dispRenderH > maxTileH) dispRenderH = maxTileH;
                                }
                                std::wstring perfText = FormatPerformanceInfo(perfStats.fps, perfStats.frameTimeMs,
                                    dispRenderW, dispRenderH, windowW, windowH);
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
                                    // Copy pixels row-by-row to D3D12 upload buffer (256-byte aligned rows)
                                    const uint8_t* src = (const uint8_t*)pixels;
                                    for (uint32_t row = 0; row < HUD_PIXEL_HEIGHT; row++) {
                                        memcpy(hudUploadMapped + row * hudUploadRowPitch,
                                            src + row * srcRowPitch,
                                            HUD_PIXEL_WIDTH * 4);
                                    }
                                    UnmapHud(*hud);

                                    // Record D3D12 commands: copy upload buffer to HUD swapchain texture
                                    ID3D12Resource* hudTex = (*hudSwapchainImages)[hudImageIndex].texture;

                                    hudCmdAllocator->Reset();
                                    hudCmdList->Reset(hudCmdAllocator, nullptr);

                                    // Barrier: COMMON -> COPY_DEST
                                    D3D12_RESOURCE_BARRIER barrier = {};
                                    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                    barrier.Transition.pResource = hudTex;
                                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
                                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                                    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                    hudCmdList->ResourceBarrier(1, &barrier);

                                    // CopyTextureRegion from upload buffer
                                    D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
                                    srcLoc.pResource = hudUploadBuffer;
                                    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                                    srcLoc.PlacedFootprint.Offset = 0;
                                    srcLoc.PlacedFootprint.Footprint.Format = (DXGI_FORMAT)xr->hudSwapchain.format;
                                    srcLoc.PlacedFootprint.Footprint.Width = HUD_PIXEL_WIDTH;
                                    srcLoc.PlacedFootprint.Footprint.Height = HUD_PIXEL_HEIGHT;
                                    srcLoc.PlacedFootprint.Footprint.Depth = 1;
                                    srcLoc.PlacedFootprint.Footprint.RowPitch = hudUploadRowPitch;

                                    D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
                                    dstLoc.pResource = hudTex;
                                    dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                                    dstLoc.SubresourceIndex = 0;

                                    hudCmdList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);

                                    // Barrier: COPY_DEST -> COMMON
                                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
                                    hudCmdList->ResourceBarrier(1, &barrier);

                                    hudCmdList->Close();

                                    // Execute and wait
                                    ID3D12CommandList* lists[] = { hudCmdList };
                                    renderer->commandQueue->ExecuteCommandLists(1, lists);
                                    hudFenceValue++;
                                    renderer->commandQueue->Signal(hudFence, hudFenceValue);
                                    if (hudFence->GetCompletedValue() < hudFenceValue) {
                                        hudFence->SetEventOnCompletion(hudFenceValue, hudFenceEvent);
                                        WaitForSingleObject(hudFenceEvent, INFINITE);
                                    }

                                    hudSubmitted = true;
                                }

                                ReleaseHudSwapchainImage(*xr);
                            }
                        }
                    }
                }

                // #439 cases 2/3/4 activation: create + fill the panel
                // swapchain(s) (+ the explicit Tier-2 island mask for case 2) a
                // few frames in, once the session is running and dims settled.
                if (g_l2dPanel && !g_l2dActive && g_l2dFrameCounter >= g_l2dActivationFrame) {
                    static bool attempted = false;
                    if (!attempted) {
                        attempted = true;
                        uint32_t winW = g_windowWidth;
                        uint32_t winH = g_windowHeight;
                        uint32_t pw = winW * 3 / 8;
                        uint32_t ph = winH * 5 / 16;
                        // #491 validation aid: DXR_LOCAL2D_OVERCUBE centers the
                        // panel over the cube + uses the diagonal-stripes variant
                        // (clearest read of glass-over-3D).
                        const char* oc = getenv("DXR_LOCAL2D_OVERCUBE");
                        bool overCube = (oc && *oc == '1');
                        int p1variant = overCube ? 1 : 0;
                        if (overCube) {
                            g_panel1Rect.offset = {(int32_t)(winW / 2 - pw / 2), (int32_t)(winH / 2 - ph / 2)};
                        } else {
                            g_panel1Rect.offset = {(int32_t)(winW / 16), (int32_t)(winH * 9 / 16)};
                        }
                        g_panel1Rect.extent = {(int32_t)pw, (int32_t)ph};
                        bool ok = CreateAndFillL2DPanel(*xr, renderer->device.Get(), renderer->commandQueue.Get(),
                                                        pw, ph, p1variant, g_panel1);

                        // #491 part 3 — large backdrop submitted BEFORE the projection.
                        if (ok && g_l2dBackdropVariant != 0) {
                            uint32_t bw = winW * 3 / 4;
                            uint32_t bh = winH * 3 / 4;
                            g_backdropRect.offset = {(int32_t)(winW / 2 - bw / 2), (int32_t)(winH / 2 - bh / 2)};
                            g_backdropRect.extent = {(int32_t)bw, (int32_t)bh};
                            ok = CreateAndFillL2DPanel(*xr, renderer->device.Get(), renderer->commandQueue.Get(),
                                                       bw, bh, g_l2dBackdropVariant, g_backdrop);
                        }

                        if (ok && g_l2dPanel2) {
                            // Overlaps panel 1's top-right quadrant — list-order
                            // stacking check (panel 2 is later = on top).
                            g_panel2Rect.offset = {g_panel1Rect.offset.x + (int32_t)(pw / 2),
                                                   g_panel1Rect.offset.y - (int32_t)(ph / 4)};
                            g_panel2Rect.extent = {(int32_t)pw, (int32_t)ph};
                            ok = CreateAndFillL2DPanel(*xr, renderer->device.Get(), renderer->commandQueue.Get(),
                                                       pw, ph, 1, g_panel2);
                        }

                        if (ok && g_l2dMask && g_zone.available && g_zone.pfnCreate && g_zone.pfnSetRects &&
                            g_zone.pfnSubmit) {
                            XrLocal3DZoneMaskCreateInfoDXR mci = {
                                (XrStructureType)XR_TYPE_LOCAL_3D_ZONE_MASK_CREATE_INFO_DXR};
                            mci.maskWidth = 0; // runtime picks the window backing size
                            mci.maskHeight = 0;
                            ok = XR_SUCCEEDED(g_zone.pfnCreate(xr->session, &mci, &g_zone.mask));
                            if (ok) {
                                // Two 3D islands: a large center-right one and a
                                // small top-left one. Everything else is 2D — the
                                // panel where it covers, desktop (final.a = 0)
                                // where nothing does.
                                XrRect2Di islands[2];
                                islands[0].offset = {(int32_t)(winW * 7 / 16), (int32_t)(winH / 4)};
                                islands[0].extent = {(int32_t)(winW * 7 / 16), (int32_t)(winH / 2)};
                                islands[1].offset = {(int32_t)(winW / 16), (int32_t)(winH / 16)};
                                islands[1].extent = {(int32_t)(winW / 4), (int32_t)(winH / 4)};
                                ok = XR_SUCCEEDED(g_zone.pfnSetRects(
                                    g_zone.mask, 2, islands));
                                if (ok && g_l2dMaskTier3) {
                                  DrawTier3StrokeD3D12(
                                      renderer->device.Get(),
                                      renderer->commandQueue.Get());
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

                // End frame. #439 cases 2/3/4: when Local2D panels are active,
                // build the layer list manually (projection + panels in list
                // order) and submit raw — the shared EndFrame helpers don't
                // carry the Local2D layer type. Otherwise the normal paths.
                // ADR-041: submit the located count (the rendered count is
                // eyeCount).
                LOG_INFO("[FRAME] EndFrame: rendered=%d hudSubmitted=%d "
                         "viewCount=%u (rendered=%d)",
                         rendered, hudSubmitted, locatedCount, eyeCount);
                if (g_l2dActive && g_panel1.swapchain != XR_NULL_HANDLE) {
                    XrCompositionLayerProjection projLayer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
                    projLayer.space = xr->localSpace;
                    projLayer.viewCount = locatedCount;
                    projLayer.views = projectionViews.data();

                    XrCompositionLayerLocal2DDXR panel1Layer = {
                        (XrStructureType)XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR};
                    XrCompositionLayerLocal2DDXR panel2Layer = {
                        (XrStructureType)XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR};
                    XrCompositionLayerLocal2DDXR backdropLayer = {
                        (XrStructureType)XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR};
                    const XrCompositionLayerBaseHeader* layers[4] = {nullptr, nullptr, nullptr, nullptr};
                    uint32_t layerCount = 0;

                    // #491 part 3 — backdrop BEFORE the projection (a 2D-under layer).
                    if (g_l2dBackdropVariant != 0 && g_backdrop.swapchain != XR_NULL_HANDLE) {
                        backdropLayer.layerFlags = 0; // premultiplied bytes
                        backdropLayer.subImage.swapchain = g_backdrop.swapchain;
                        backdropLayer.subImage.imageRect.offset = {0, 0};
                        backdropLayer.subImage.imageRect.extent = {(int32_t)g_backdrop.w, (int32_t)g_backdrop.h};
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

                    // ALPHA_BLEND is what makes the desktop show through where
                    // the mask is 2D + the layer alpha < 1 (§4.2 output rule +
                    // the panel's half-transparent border). runtimeSupportsAlphaBlend
                    // is resolved by the pre-activation frames' SelectEnvBlendMode.
                    XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
                    endInfo.displayTime = frameState.predictedDisplayTime;
                    endInfo.environmentBlendMode = xr->runtimeSupportsAlphaBlend
                        ? XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND
                        : XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                    endInfo.layerCount = layerCount;
                    endInfo.layers = layers;
                    xrEndFrame(xr->session, &endInfo);
                } else if (rendered && hudSubmitted) {
                    float hudAR = (float)HUD_PIXEL_WIDTH / (float)HUD_PIXEL_HEIGHT;
                    float windowAR = (windowW > 0 && windowH > 0) ? (float)windowW / (float)windowH : 1.0f;
                    float fracW = HUD_WIDTH_FRACTION;
                    float fracH = fracW * windowAR / hudAR;
                    if (fracH > 1.0f) { fracH = 1.0f; fracW = hudAR / windowAR; }
                    EndFrameWithWindowSpaceHud(
                        *xr, frameState.predictedDisplayTime,
                        projectionViews.data(), 0.0f, 0.0f, fracW, fracH, 0.0f,
                        locatedCount);
                } else if (rendered) {
                    EndFrame(*xr, frameState.predictedDisplayTime,
                             projectionViews.data(), locatedCount);
                } else {
                    XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
                    endInfo.displayTime = frameState.predictedDisplayTime;
                    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                    endInfo.layerCount = 0;
                    endInfo.layers = nullptr;
                    xrEndFrame(xr->session, &endInfo);
                }
                g_l2dFrameCounter++;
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

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    (void)hPrevInstance;

    if (!InitializeLogging(APP_NAME)) {
        MessageBox(nullptr, L"Failed to initialize logging", L"Warning", MB_OK | MB_ICONWARNING);
    }

    LOG_INFO("=== SR Cube OpenXR Ext D3D12 Application ===");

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
        // #491 part 3 — DXR_LOCAL2D_BACKDROP=1 ⟹ opaque (variant 2); =2 ⟹
        // semi-transparent (variant 3). Implies the panel path.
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

    // Initialize OpenXR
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

    // XR_DXR_cursor_depth spec v5: who draws the cursor. Default: the runtime.
    if (g_hasCursorDepthExt) {
        const char* drawWho = getenv("DISPLAYXR_CURSOR_DEPTH_DRAW");
        const bool wantApp = drawWho != nullptr && strcmp(drawWho, "app") == 0;
        if (!wantApp && g_cursorDepthSpecVersion >= 5) {
            g_cursorRuntimeDraw = true;
            const char* sprite = getenv("DISPLAYXR_CURSOR_DEPTH_SPRITE");
            g_cursorCustomSprite = sprite != nullptr && strcmp(sprite, "custom") == 0;
        } else if (!wantApp) {
            LOG_WARN("XR_DXR_cursor_depth v%u has no runtime-drawn cursor (needs v5) - hint only, OS cursor kept",
                     g_cursorDepthSpecVersion);
        }
        LOG_INFO("XR_DXR_cursor_depth draw: %s",
                 !g_cursorRuntimeDraw ? "APP (hint + placement only; OS cursor kept, no in-app crosshair)"
                 : g_cursorCustomSprite ? "RUNTIME, custom sprite (cyan ring)"
                                        : "RUNTIME, default look");
        const char* src = getenv("DISPLAYXR_CURSOR_DEPTH_SOURCE");
        if (src != nullptr && strcmp(src, "measured") == 0) {
            if (g_cursorDepthSpecVersion >= 7) {
                g_cursorMeasured = true;
            } else {
                LOG_WARN("DISPLAYXR_CURSOR_DEPTH_SOURCE=measured needs XR_DXR_cursor_depth v7 (have v%u) - "
                         "keeping the app hit test",
                         g_cursorDepthSpecVersion);
            }
        }
        LOG_INFO("XR_DXR_cursor_depth source: %s",
                 g_cursorMeasured ? "MEASURED DISPARITY (runtime block-matches the views)" : "app hit test");
    }
    {
        const char* sp = getenv("DISPLAYXR_STEREO_PHOTO");
        g_stereoPhoto = g_cursorMeasured || (sp != nullptr && sp[0] == '1');
    }

    {
        std::string bad;
        if (g_weavePattern.loadFromEnvironment(bad)) {
            if (!bad.empty()) {
                LOG_ERROR("weave pattern: cannot load %s", bad.c_str());
                CleanupOpenXR(xr);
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

    // Get D3D12 graphics requirements
    LUID adapterLuid;
    if (!GetD3D12GraphicsRequirements(xr, &adapterLuid)) {
        LOG_ERROR("Failed to get D3D12 graphics requirements");
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Initialize D3D12
    D3D12Renderer renderer = {};
    if (!InitializeD3D12WithLUID(renderer, adapterLuid)) {
        LOG_ERROR("D3D12 initialization failed");
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    // Create session
    if (!CreateSession(xr, renderer.device.Get(), renderer.commandQueue.Get(), hwnd)) {
        LOG_ERROR("OpenXR session creation failed");
        CleanupD3D12(renderer);
        CleanupOpenXR(xr);
        ShutdownLogging();
        return 1;
    }

    if (!CreateSpaces(xr)) {
        LOG_ERROR("Reference space creation failed");
        CleanupOpenXR(xr);
        CleanupD3D12(renderer);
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
        CleanupD3D12(renderer);
        ShutdownLogging();
        return 1;
    }
    // Before the render thread starts: the fill runs on the app queue.
    if (g_cursorRuntimeDraw && g_cursorCustomSprite &&
        !CreateCursorSprite(xr, renderer.device.Get(), renderer.commandQueue.Get())) {
        LOG_WARN("Cursor sprite swapchain creation failed - using the runtime's default look");
        g_cursorCustomSprite = false;
    }

    // Enumerate D3D12 swapchain images (single SBS swapchain)
    std::vector<XrSwapchainImageD3D12KHR> swapchainImages;
    int rtvBaseIndex = 0;
    {
        uint32_t count = xr.swapchain.imageCount;
        swapchainImages.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
        xrEnumerateSwapchainImages(xr.swapchain.swapchain, count, &count,
            (XrSwapchainImageBaseHeader*)swapchainImages.data());
        LOG_INFO("Enumerated %u D3D12 swapchain images", count);

        // Collect ID3D12Resource pointers for RTV creation
        std::vector<ID3D12Resource*> textures(count);
        for (uint32_t i = 0; i < count; i++) {
            textures[i] = swapchainImages[i].texture;
        }

        rtvBaseIndex = (int)renderer.rtvCount;
        if (!CreateSwapchainRTVs(renderer, textures.data(), count,
            xr.swapchain.width, xr.swapchain.height,
            (DXGI_FORMAT)xr.swapchain.format)) {
            LOG_ERROR("Failed to create RTVs");
            CleanupOpenXR(xr);
            CleanupD3D12(renderer);
            ShutdownLogging();
            return 1;
        }
    }

    // Initialize HUD renderer (standalone D3D11 device for text rendering)
    HudRenderer hudRenderer = {};
    bool hudOk = InitializeHudRenderer(hudRenderer, HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT);
    if (!hudOk) {
        LOG_WARN("HUD renderer init failed - HUD will not be displayed");
    }

    // Create HUD swapchain for window-space layer submission
    std::vector<XrSwapchainImageD3D12KHR> hudSwapImages;
    if (hudOk) {
        if (CreateHudSwapchain(xr, HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT)) {
            uint32_t count = xr.hudSwapchain.imageCount;
            hudSwapImages.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
            xrEnumerateSwapchainImages(xr.hudSwapchain.swapchain, count, &count,
                (XrSwapchainImageBaseHeader*)hudSwapImages.data());
            LOG_INFO("HUD swapchain: enumerated %u D3D12 images", count);
        } else {
            LOG_WARN("HUD swapchain creation failed - HUD will not be displayed");
            hudOk = false;
        }
    }

    // Create D3D12 upload resources for HUD pixel transfer
    ComPtr<ID3D12Resource> hudUploadBuffer;
    uint8_t* hudUploadMapped = nullptr;
    ComPtr<ID3D12CommandAllocator> hudCmdAllocator;
    ComPtr<ID3D12GraphicsCommandList> hudCmdList;
    ComPtr<ID3D12Fence> hudFence;
    HANDLE hudFenceEvent = nullptr;
    // Row pitch must be aligned to D3D12_TEXTURE_DATA_PITCH_ALIGNMENT (256 bytes)
    uint32_t hudUploadRowPitch = (HUD_PIXEL_WIDTH * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)
        & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);

    if (hudOk) {
        // Upload buffer (UPLOAD heap, persistently mapped)
        D3D12_HEAP_PROPERTIES heapProps = {};
        heapProps.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bufDesc = {};
        bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufDesc.Width = (UINT64)hudUploadRowPitch * HUD_PIXEL_HEIGHT;
        bufDesc.Height = 1;
        bufDesc.DepthOrArraySize = 1;
        bufDesc.MipLevels = 1;
        bufDesc.SampleDesc.Count = 1;
        bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        HRESULT hr = renderer.device->CreateCommittedResource(
            &heapProps, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
            IID_PPV_ARGS(&hudUploadBuffer));
        if (FAILED(hr)) {
            LOG_WARN("Failed to create HUD upload buffer: 0x%08X", hr);
            hudOk = false;
        }

        if (hudOk) {
            D3D12_RANGE readRange = {0, 0}; // no CPU reads
            hr = hudUploadBuffer->Map(0, &readRange, (void**)&hudUploadMapped);
            if (FAILED(hr)) {
                LOG_WARN("Failed to map HUD upload buffer: 0x%08X", hr);
                hudOk = false;
            }
        }

        if (hudOk) {
            hr = renderer.device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&hudCmdAllocator));
            if (FAILED(hr)) {
                LOG_WARN("Failed to create HUD command allocator: 0x%08X", hr);
                hudOk = false;
            }
        }

        if (hudOk) {
            hr = renderer.device->CreateCommandList(
                0, D3D12_COMMAND_LIST_TYPE_DIRECT, hudCmdAllocator.Get(), nullptr,
                IID_PPV_ARGS(&hudCmdList));
            if (FAILED(hr)) {
                LOG_WARN("Failed to create HUD command list: 0x%08X", hr);
                hudOk = false;
            } else {
                hudCmdList->Close(); // start in closed state
            }
        }

        if (hudOk) {
            hr = renderer.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&hudFence));
            if (FAILED(hr)) {
                LOG_WARN("Failed to create HUD fence: 0x%08X", hr);
                hudOk = false;
            } else {
                hudFenceEvent = CreateEvent(nullptr, FALSE, FALSE, nullptr);
            }
        }

        if (hudOk) {
            LOG_INFO("HUD D3D12 resources created (%ux%u, row pitch %u)", HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT, hudUploadRowPitch);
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
    g_inputState.renderingModeCount = xr.renderingModeCount;

    std::thread renderThread(RenderThreadFunc, hwnd, &xr, &renderer,
        &swapchainImages, rtvBaseIndex,
        hudOk ? &hudRenderer : nullptr,
        hudOk ? &hudSwapImages : nullptr,
        hudUploadBuffer.Get(), hudUploadMapped, hudUploadRowPitch,
        hudCmdAllocator.Get(), hudCmdList.Get(), hudFence.Get(), hudFenceEvent);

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

    // Clean up HUD resources
    if (hudFenceEvent) CloseHandle(hudFenceEvent);
    hudFence.Reset();
    hudCmdList.Reset();
    hudCmdAllocator.Reset();
    if (hudUploadMapped && hudUploadBuffer) {
        hudUploadBuffer->Unmap(0, nullptr);
        hudUploadMapped = nullptr;
    }
    hudUploadBuffer.Reset();
    if (hudOk) CleanupHudRenderer(hudRenderer);

    g_xr = nullptr;
    if (g_cursorSprite != XR_NULL_HANDLE) {
        xrDestroySwapchain(g_cursorSprite);
        g_cursorSprite = XR_NULL_HANDLE;
    }
    CleanupOpenXR(xr);
    CleanupD3D12(renderer);

    DestroyWindow(hwnd);
    UnregisterClass(WINDOW_CLASS, hInstance);

    LOG_INFO("Application shutdown complete");
    ShutdownLogging();

    return 0;
}
