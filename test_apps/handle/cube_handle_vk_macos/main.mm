// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  macOS Vulkan OpenXR spinning cube with external window binding
 *
 * Demonstrates XR_DXR_cocoa_window_binding: the app creates its own
 * NSWindow + MetalView (with CAMetalLayer) and passes the NSView to
 * the runtime via the extension. The runtime renders into the app's
 * window instead of creating its own.
 *
 * Features:
 * - App creates and owns the NSWindow (XR_DXR_cocoa_window_binding)
 * - Mouse drag camera, WASD/QE movement, scroll zoom
 * - XR_DXR_display_info: Kooima projection, display metrics
 * - 2D/3D toggle (V key) via xrRequestDisplayModeDXR
 * - 1/2/3 keys for rendering modes (SBS/anaglyph/blend) via xrRequestDisplayRenderingModeDXR
 * - Tab: toggle HUD overlay, Space: reset camera, ESC: quit
 */

#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>

#include <vulkan/vulkan.h>

#define XR_USE_GRAPHICS_API_VULKAN
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/XR_DXR_cocoa_window_binding.h>
#include <openxr/XR_DXR_display_info.h>
#include <openxr/XR_DXR_atlas_capture.h>
#include <openxr/XR_DXR_view_rig.h>
#include <openxr/XR_DXR_cursor_depth.h>
#include "cursor_depth.h" // dxr::CursorDepth — XR_DXR_cursor_depth bookkeeping (ADR-046)
#include "stereo_photo_test.h" // XR_DXR_cursor_depth v7 test content (ADR-046 Amendment 3)
#include "lift_cpu_probe.h" // --lift: XR_DXR_lift spec 4 over CPU images (POSIX v1)
#include <openxr/XR_DXR_spatial_workspace.h>
#include "dxr_view_config.h" // #1486 PRIMARY_MULTIVIEW_DXR opt-in
#include "dxr_worst_case.h"  // INV-4.2: size the swapchain once at the stated worst case
#include "dxr_stylus.h"      // --stylus: the shared OpenXR half (ADR-034 Amendment 8)

#include <algorithm>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <chrono>
#include <utility>
#include <vector>

#include <mach-o/dyld.h>
#include <unistd.h>

#include "view_params.h"
#include "mode_switch.h" // dxr::ModeSwitch — smooth 2D<->3D disparity ramp (step() per frame)
#include "mode_switch_test_knob.h" // DXR_TEST_MODE_TOGGLE_S scripted toggles + ramp trace
#include "rig_mode.h"
#include "projection_depth.h"
#include "atlas_capture.h"
#include "xr_window_space_hud.h"
#include "hud_renderer_macos.h"

// stb_image implementation TU lives in displayxr::common (stb_image_impl_macos.cpp) — declarations only here (#396 W4).
#include "stb_image.h"

#include "color_policy.h"
#include <vk_frame_ring.h> // dxr::VkFrameRing — INV-4.10 frame-submit discipline

// ============================================================================
// Logging
// ============================================================================

#define LOG_INFO(fmt, ...)  fprintf(stdout, "[INFO]  " fmt "\n", ##__VA_ARGS__)
#define LOG_WARN(fmt, ...)  fprintf(stderr, "[WARN]  " fmt "\n", ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...) fprintf(stderr, "[ERROR] " fmt "\n", ##__VA_ARGS__)

// ============================================================================
// Stylus mode (ADR-034 Amendment 8) — optional, `--stylus` / DXR_STYLUS=1.
//
// Binds /interaction_profiles/logitech/mx_ink_stylus_logitech
// (XR_LOGITECH_mx_ink_stylus_interaction) through the shared
// test_apps/common/dxr_stylus.h and draws the pen: the tip marker (grows with
// tip force), the barrel and the aim ray with the textured cube, plus a
// three-axis jack at the tip and the ray as lines in the pressure colour
// (green = hovering, through yellow to red, blue = docked), drawn with the
// cursor-sprite line pipeline (this app's only coloured one; depth test off,
// so the lines are never occluded). A rising edge of the front cluster click
// buzzes that hand. Drive it with the sim-stylus provider
// (DXR_INPUT_SIM_STYLUS_ENABLE=1) or any stylus input provider.
// ============================================================================

static bool g_stylusMode = false;
static bool g_hasMxInkExt = false; // XR_LOGITECH_mx_ink_stylus_interaction enabled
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

//! --lift / DISPLAYXR_LIFT_PROBE=1 (test_apps/common/lift_cpu_probe.h).
static dxr_test::LiftCpuProbe g_liftProbe;

#define XR_CHECK(call) \
    do { \
        XrResult _r = (call); \
        if (XR_FAILED(_r)) { \
            LOG_ERROR("%s failed: %d", #call, (int)_r); \
            return false; \
        } \
    } while (0)

#define VK_CHECK(call) \
    do { \
        VkResult _r = (call); \
        if (_r != VK_SUCCESS) { \
            LOG_ERROR("%s failed: %d", #call, (int)_r); \
            return false; \
        } \
    } while (0)

// ============================================================================
// Input state (ported from test_apps/common/input_handler.h)
// ============================================================================

struct InputState {
    // Mouse drag for camera look
    float yaw = 0.0f;
    float pitch = 0.0f;

    // WASD/QE movement keys (held state)
    bool keyW = false, keyA = false, keyS = false, keyD = false;
    bool keyE = false, keyQ = false;

    // Camera position
    float cameraPosX = 0.0f, cameraPosY = 0.0f, cameraPosZ = 0.0f;

    // View reset
    bool resetViewRequested = false;

    // Stereo camera parameters (IPD, parallax, perspective, scale/zoom)
    ViewParams viewParams;

    // HUD toggle (Tab)
    bool hudVisible = true;

    // Rendering mode REQUESTS — single source of truth lives on the runtime
    // side (read back as xr.currentModeIndex after the runtime's
    // XrEventDataRenderingModeChangedDXR lands). Keys emit transient requests;
    // the actual current mode is never mirrored here.
    uint32_t renderingModeCount = 0;             // mirror of xr.renderingModeCount for keypress bounds
    bool cycleRenderingModeRequested = false;    // V key
    int32_t absoluteRenderingModeRequested = -1; // 0-8 keys; -1 = none

    // Camera vs display mode toggle (C key)
    bool cameraMode = false;
    float nominalViewerZ = 0.5f;  // Cached from runtime for camera-mode init
    bool rigModeToggleRequested = false;
    float canvasWidthM = 0.0f;
    float canvasHeightM = 0.0f;
    float initialVirtualDisplayHeight = 0.0f;

    // Eye tracking mode toggle (T key)
    bool eyeTrackingModeToggleRequested = false;

    // 'I' key: snapshot the rendered atlas (cols × rows × renderW × renderH)
    // to ~/Pictures/DisplayXR/<app>-<N>_<cols>x<rows>.png. Skipped for 1×1.
    bool captureAtlasRequested = false;
};

// ============================================================================
// Globals
// ============================================================================

static volatile bool g_running = true;
static NSWindow *g_window = nil;
static NSView *g_metalView = nil;
// Cube test apps start with the WSUI HUD hidden — it skews perf comparisons
// against HUD-less apps (avatar, Unity). Shift+Tab shows it when wanted.
static InputState g_input = [] { InputState s; s.hudVisible = false; return s; }();
// Smooth 2D<->3D disparity ramp (displayxr-common mode_switch.h). macOS has its
// own session + InputState, not the Windows-only XrSessionManager, so it calls
// the platform-neutral dxr::ModeSwitch::step() directly (defaults: 0.18 s).
static dxr::ModeSwitch g_modeSwitch;
// DXR_TEST_MODE_TOGGLE_S: scripted 3D<->2D toggles + per-frame ramp trace.
static dxr_test::ModeSwitchToggleKnob g_modeSwitchKnob;
static const float CAMERA_HALF_TAN_VFOV = 0.32491969623f; // tan(18°) → 36° vFOV

// Borderless fullscreen state
static bool g_fullscreen = false;
static NSRect g_savedWindowFrame = {};
static NSUInteger g_savedWindowStyle = 0;

static void ToggleBorderlessFullscreen() {
    if (g_fullscreen) {
        // Restore windowed mode
        [g_window setStyleMask:g_savedWindowStyle];
        [g_window setFrame:g_savedWindowFrame display:YES animate:NO];
        [g_window setLevel:NSNormalWindowLevel];
        g_fullscreen = false;
        LOG_INFO("Exited fullscreen");
    } else {
        // Save state and go borderless fullscreen
        g_savedWindowStyle = [g_window styleMask];
        g_savedWindowFrame = [g_window frame];
        NSScreen *screen = [g_window screen] ?: [NSScreen mainScreen];
        [g_window setStyleMask:NSWindowStyleMaskBorderless];
        [g_window setFrame:[screen frame] display:YES animate:NO];
        [g_window setLevel:NSStatusWindowLevel]; // above menu bar
        g_fullscreen = true;
        LOG_INFO("Entered fullscreen");
    }
}

// Performance stats
static double g_avgFrameTime = 0.0;
static uint64_t g_frameCount = 0;
static float g_hudUpdateTimer = 0.0f;

// Render/window dimensions for HUD
static uint32_t g_renderW = 0, g_renderH = 0;
static uint32_t g_windowW = 0, g_windowH = 0;

// HUD window-space layer (XR_EXT_window_space_layer): replaces the legacy
// NSView overlay so the runtime composes the HUD via the proper extension
// path on macOS. Same constants as the other macOS test apps.
static const uint32_t HUD_PIXEL_WIDTH = 380;
static const uint32_t HUD_PIXEL_HEIGHT = 470;
static const float HUD_WIDTH_FRACTION = 0.20f;

// #1581 — DXR_TEST_QUAD=1 submits real XrCompositionLayerQuad layers so the
// vk_native quad pass can be judged on pixels. Default OFF: without it this
// app's layer list is byte-identical to before.
//
// Three quads, all sharing one deliberately NON-symmetric 256x256 probe
// texture (coloured checker, a large "Q" with its tail bottom-right, four
// distinct corner blocks, an 8 px white border, and a half-alpha quadrant):
//   (A) LOCAL space, axis-aligned, BOTH eyes, STRAIGHT alpha — the
//       measurement / alpha / stereo-disparity quad.
//   (B) LOCAL space, yawed -15 deg about up, BOTH eyes, PREMULTIPLIED — the
//       other blend state, and a world-locked non-fronto-parallel case.
//   (C) LOCAL space, LEFT EYE ONLY, straight alpha — the eye-visibility
//       check (see the submission site for why it is not VIEW space).
// Sizes and positions are fractions of the CANVAS, not absolute metres: a 3D
// display's Kooima frustum is narrow and strongly off-axis, so metre-scale
// poses tuned for an HMD land off-tile. Values match the GL (#1581) and Metal
// (#1584) probes so the three backends' atlas dumps are directly comparable.
static bool g_quadTest = false;
static bool g_quadActive = false;
static XrSwapchain g_quadSwapchain = XR_NULL_HANDLE;
static VkImage g_quadVkImage = VK_NULL_HANDLE;
static uint32_t g_quadTexSize = 256;
static const float kQuadFracA = 0.53f;  // (A) edge, as a fraction of canvas height
static const float kQuadFracB = 0.67f;  // (B)
static const float kQuadFracC = 0.375f; // (C)

// (A)'s LOCAL pose, in canvas units. The ZDP is the display plane (z = 0), so
// a quad AT z = 0 has zero stereo disparity and tells you nothing; (A) is
// placed just BEHIND it, at about the depth of the spinning cube, so its
// per-tile offset is directly comparable with the cube's. It also sits over
// the cube, so its half-alpha quadrant has something to show through.
static const float kQuadAx = 0.057f;  // × canvas width
static const float kQuadAy = 0.207f;  // × canvas height
static const float kQuadAz = -0.08f;  // × canvas height (-z = behind the plane)
static const uint64_t kQuadActivationFrame = 10;

// Cached HUD section strings, refreshed at HUD throttle rate (~2 Hz).
static std::wstring g_hudSessionText, g_hudModeText, g_hudPerfText;
static std::wstring g_hudDisplayText, g_hudEyeText, g_hudCameraText;
static std::wstring g_hudStereoText, g_hudHelpText;

// ============================================================================
// Inline math — column-major float[16] matrices
// ============================================================================

static void mat4_identity(float* m) {
    memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void mat4_multiply(float* out, const float* a, const float* b) {
    float tmp[16];
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++) {
                sum += a[k * 4 + row] * b[col * 4 + k];
            }
            tmp[col * 4 + row] = sum;
        }
    }
    memcpy(out, tmp, sizeof(tmp));
}

static void mat4_translation(float* m, float tx, float ty, float tz) {
    mat4_identity(m);
    m[12] = tx;
    m[13] = ty;
    m[14] = tz;
}

static void mat4_scale(float* m, float sx, float sy, float sz) {
    mat4_identity(m);
    m[0] = sx;
    m[5] = sy;
    m[10] = sz;
}

static void mat4_rotation_y(float* m, float angle) {
    mat4_identity(m);
    float c = cosf(angle), s = sinf(angle);
    m[0] = c;   m[8] = s;
    m[2] = -s;  m[10] = c;
}

static void mat4_from_xr_fov(float* m, XrFovf fov, float nearZ, float farZ) {
    float tanL = tanf(fov.angleLeft);
    float tanR = tanf(fov.angleRight);
    float tanU = tanf(fov.angleUp);
    float tanD = tanf(fov.angleDown);
    float w = tanR - tanL;
    float h = tanU - tanD;
    memset(m, 0, 16 * sizeof(float));
    m[0]  = 2.0f / w;
    m[5]  = 2.0f / h;
    m[8]  = (tanR + tanL) / w;
    m[9]  = (tanU + tanD) / h;
    m[10] = -(farZ + nearZ) / (farZ - nearZ);
    m[11] = -1.0f;
    m[14] = -(2.0f * farZ * nearZ) / (farZ - nearZ);
}

static void mat4_view_from_xr_pose(float* viewMat, XrPosef pose) {
    float qx = pose.orientation.x, qy = pose.orientation.y;
    float qz = pose.orientation.z, qw = pose.orientation.w;

    float rot[16];
    mat4_identity(rot);
    rot[0]  = 1 - 2*(qy*qy + qz*qz);
    rot[1]  = 2*(qx*qy + qz*qw);
    rot[2]  = 2*(qx*qz - qy*qw);
    rot[4]  = 2*(qx*qy - qz*qw);
    rot[5]  = 1 - 2*(qx*qx + qz*qz);
    rot[6]  = 2*(qy*qz + qx*qw);
    rot[8]  = 2*(qx*qz + qy*qw);
    rot[9]  = 2*(qy*qz - qx*qw);
    rot[10] = 1 - 2*(qx*qx + qy*qy);

    // Transpose rotation (inverse of orthonormal)
    float invRot[16];
    mat4_identity(invRot);
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            invRot[j*4+i] = rot[i*4+j];

    float invTrans[16];
    mat4_translation(invTrans, -pose.position.x, -pose.position.y, -pose.position.z);
    mat4_multiply(viewMat, invRot, invTrans);
}

// Quaternion from yaw/pitch (matches DirectX::XMQuaternionRotationRollPitchYaw(pitch, yaw, 0))
static void quat_from_yaw_pitch(float yaw, float pitch, XrQuaternionf* out) {
    float cy = cosf(yaw / 2.0f), sy = sinf(yaw / 2.0f);
    float cp = cosf(pitch / 2.0f), sp = sinf(pitch / 2.0f);
    out->w = cy * cp;
    out->x = cy * sp;
    out->y = sy * cp;
    out->z = -sy * sp;
}

// Rotate vec3 by quaternion: v' = q * v * q^-1
static void quat_rotate_vec3(XrQuaternionf q, float vx, float vy, float vz,
    float* ox, float* oy, float* oz) {
    float tx = 2.0f * (q.y * vz - q.z * vy);
    float ty = 2.0f * (q.z * vx - q.x * vz);
    float tz = 2.0f * (q.x * vy - q.y * vx);
    *ox = vx + q.w * tx + (q.y * tz - q.z * ty);
    *oy = vy + q.w * ty + (q.z * tx - q.x * tz);
    *oz = vz + q.w * tz + (q.x * ty - q.y * tx);
}

// Display-local eye distance for the ZDP-anchored clip (#396 W7 consume
// path): z of (rigPose^-1 * eyeWorld). Degenerates to pose.position.z at
// identity rig pose.
static float RigLocalEyeZ(const XrPosef &rig, const XrVector3f &eyeWorld) {
    XrQuaternionf inv = {-rig.orientation.x, -rig.orientation.y,
                         -rig.orientation.z, rig.orientation.w};
    float ox, oy, oz;
    quat_rotate_vec3(inv,
                     eyeWorld.x - rig.position.x,
                     eyeWorld.y - rig.position.y,
                     eyeWorld.z - rig.position.z,
                     &ox, &oy, &oz);
    return oz;
}

// Hamilton product: a * b
static XrQuaternionf quat_multiply(XrQuaternionf a, XrQuaternionf b) {
    return {
        a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
        a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
        a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
        a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
}

// ============================================================================
// SPIR-V shaders (embedded)
// ============================================================================
// Cube vertex shader: push constant MVP, per-vertex color
static const uint32_t cubeVertSpv[] = {
    0x07230203,0x00010000,0x000d000a,0x00000028,0x00000000,0x00020011,0x00000001,0x0006000b,
    0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
    0x0009000f,0x00000000,0x00000004,0x6e69616d,0x00000000,0x0000000d,0x00000012,0x0000001c,
    0x00000025,0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,0x00000000,
    0x00060005,0x0000000b,0x505f6c67,0x65567265,0x78657472,0x00000000,0x00060006,0x0000000b,
    0x00000000,0x505f6c67,0x7469736f,0x006e6f69,0x00030005,0x0000000d,0x00000000,0x00050005,
    0x0000000f,0x68737550,0x736e6f43,0x00000074,0x00040006,0x0000000f,0x00000000,0x0070766d,
    0x00030005,0x00000011,0x00006370,0x00040005,0x00000012,0x6f506e69,0x00000073,0x00050005,
    0x0000001c,0x4374756f,0x726f6c6f,0x00000000,0x00040005,0x00000025,0x6f436e69,0x00726f6c,
    0x00050048,0x0000000b,0x00000000,0x0000000b,0x00000000,0x00030047,0x0000000b,0x00000002,
    0x00040048,0x0000000f,0x00000000,0x00000005,0x00050048,0x0000000f,0x00000000,0x00000023,
    0x00000000,0x00050048,0x0000000f,0x00000000,0x00000007,0x00000010,0x00030047,0x0000000f,
    0x00000002,0x00040047,0x00000012,0x0000001e,0x00000000,0x00040047,0x0000001c,0x0000001e,
    0x00000000,0x00040047,0x00000025,0x0000001e,0x00000001,0x00020013,0x00000002,0x00030021,
    0x00000003,0x00000002,0x00030016,0x00000006,0x00000020,0x00040017,0x00000007,0x00000006,
    0x00000004,0x0003001e,0x0000000b,0x00000007,0x00040020,0x0000000c,0x00000003,0x0000000b,
    0x0004003b,0x0000000c,0x0000000d,0x00000003,0x00040015,0x0000000e,0x00000020,0x00000001,
    0x00040018,0x00000010,0x00000007,0x00000004,0x0003001e,0x0000000f,0x00000010,0x00040020,
    0x00000014,0x00000009,0x0000000f,0x0004003b,0x00000014,0x00000011,0x00000009,0x0004002b,
    0x0000000e,0x00000013,0x00000000,0x00040020,0x00000015,0x00000009,0x00000010,0x00040017,
    0x00000018,0x00000006,0x00000003,0x00040020,0x00000019,0x00000001,0x00000018,0x0004003b,
    0x00000019,0x00000012,0x00000001,0x0004002b,0x00000006,0x0000001a,0x3f800000,0x00040020,
    0x0000001b,0x00000003,0x00000007,0x0004003b,0x0000001b,0x0000001c,0x00000003,0x00040020,
    0x00000024,0x00000001,0x00000007,0x0004003b,0x00000024,0x00000025,0x00000001,0x00050036,
    0x00000002,0x00000004,0x00000000,0x00000003,0x000200f8,0x00000005,0x00050041,0x00000015,
    0x00000016,0x00000011,0x00000013,0x0004003d,0x00000010,0x00000017,0x00000016,0x0004003d,
    0x00000018,0x0000001d,0x00000012,0x00050051,0x00000006,0x0000001e,0x0000001d,0x00000000,
    0x00050051,0x00000006,0x0000001f,0x0000001d,0x00000001,0x00050051,0x00000006,0x00000020,
    0x0000001d,0x00000002,0x00070050,0x00000007,0x00000021,0x0000001e,0x0000001f,0x00000020,
    0x0000001a,0x00050091,0x00000007,0x00000022,0x00000017,0x00000021,0x00050041,0x0000001b,
    0x00000023,0x0000000d,0x00000013,0x0003003e,0x00000023,0x00000022,0x0004003d,0x00000007,
    0x00000026,0x00000025,0x0003003e,0x0000001c,0x00000026,0x000100fd,0x00010038,
};

// Cube fragment shader: pass-through color
static const uint32_t cubeFragSpv[] = {
    0x07230203,0x00010000,0x000d000a,0x0000000d,0x00000000,0x00020011,0x00000001,0x0006000b,
    0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
    0x0007000f,0x00000004,0x00000004,0x6e69616d,0x00000000,0x00000009,0x0000000b,0x00030010,
    0x00000004,0x00000007,0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,
    0x00000000,0x00050005,0x00000009,0x4374756f,0x726f6c6f,0x00000000,0x00040005,0x0000000b,
    0x6f436e69,0x00726f6c,0x00040047,0x00000009,0x0000001e,0x00000000,0x00040047,0x0000000b,
    0x0000001e,0x00000000,0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,
    0x00000006,0x00000020,0x00040017,0x00000007,0x00000006,0x00000004,0x00040020,0x00000008,
    0x00000003,0x00000007,0x0004003b,0x00000008,0x00000009,0x00000003,0x00040020,0x0000000a,
    0x00000001,0x00000007,0x0004003b,0x0000000a,0x0000000b,0x00000001,0x00050036,0x00000002,
    0x00000004,0x00000000,0x00000003,0x000200f8,0x00000005,0x0004003d,0x00000007,0x0000000c,
    0x0000000b,0x0003003e,0x00000009,0x0000000c,0x000100fd,0x00010038,
};

// XR_DXR_cursor_depth sprite vertex shader: push constant MVP + colour (the
// textured cube's 128-byte push range, so it shares cubePipelineLayout); the
// grid fragment shader passes the colour through.
// GLSL source (regenerate via `glslangValidator -V cursor.vert -o cursor_vert.spv`):
//   #version 450
//   layout(push_constant) uniform PC { mat4 mvp; vec4 color; } pc;
//   layout(location = 0) in vec3 inPos;
//   layout(location = 0) out vec4 outColor;
//   void main() {
//       gl_Position = pc.mvp * vec4(inPos, 1.0);
//       outColor = pc.color;
//   }
static const uint32_t cursorVertSpv[] = {
    0x07230203,0x00010000,0x0008000b,0x00000028,0x00000000,0x00020011,0x00000001,0x0006000b,
    0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
    0x0008000f,0x00000000,0x00000004,0x6e69616d,0x00000000,0x0000000d,0x00000019,0x00000023,
    0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,0x00000000,0x00060005,
    0x0000000b,0x505f6c67,0x65567265,0x78657472,0x00000000,0x00060006,0x0000000b,0x00000000,
    0x505f6c67,0x7469736f,0x006e6f69,0x00070006,0x0000000b,0x00000001,0x505f6c67,0x746e696f,
    0x657a6953,0x00000000,0x00070006,0x0000000b,0x00000002,0x435f6c67,0x4470696c,0x61747369,
    0x0065636e,0x00070006,0x0000000b,0x00000003,0x435f6c67,0x446c6c75,0x61747369,0x0065636e,
    0x00030005,0x0000000d,0x00000000,0x00030005,0x00000011,0x00004350,0x00040006,0x00000011,
    0x00000000,0x0070766d,0x00050006,0x00000011,0x00000001,0x6f6c6f63,0x00000072,0x00030005,
    0x00000013,0x00006370,0x00040005,0x00000019,0x6f506e69,0x00000073,0x00050005,0x00000023,
    0x4374756f,0x726f6c6f,0x00000000,0x00030047,0x0000000b,0x00000002,0x00050048,0x0000000b,
    0x00000000,0x0000000b,0x00000000,0x00050048,0x0000000b,0x00000001,0x0000000b,0x00000001,
    0x00050048,0x0000000b,0x00000002,0x0000000b,0x00000003,0x00050048,0x0000000b,0x00000003,
    0x0000000b,0x00000004,0x00030047,0x00000011,0x00000002,0x00040048,0x00000011,0x00000000,
    0x00000005,0x00050048,0x00000011,0x00000000,0x00000007,0x00000010,0x00050048,0x00000011,
    0x00000000,0x00000023,0x00000000,0x00050048,0x00000011,0x00000001,0x00000023,0x00000040,
    0x00040047,0x00000019,0x0000001e,0x00000000,0x00040047,0x00000023,0x0000001e,0x00000000,
    0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,0x00000006,0x00000020,
    0x00040017,0x00000007,0x00000006,0x00000004,0x00040015,0x00000008,0x00000020,0x00000000,
    0x0004002b,0x00000008,0x00000009,0x00000001,0x0004001c,0x0000000a,0x00000006,0x00000009,
    0x0006001e,0x0000000b,0x00000007,0x00000006,0x0000000a,0x0000000a,0x00040020,0x0000000c,
    0x00000003,0x0000000b,0x0004003b,0x0000000c,0x0000000d,0x00000003,0x00040015,0x0000000e,
    0x00000020,0x00000001,0x0004002b,0x0000000e,0x0000000f,0x00000000,0x00040018,0x00000010,
    0x00000007,0x00000004,0x0004001e,0x00000011,0x00000010,0x00000007,0x00040020,0x00000012,
    0x00000009,0x00000011,0x0004003b,0x00000012,0x00000013,0x00000009,0x00040020,0x00000014,
    0x00000009,0x00000010,0x00040017,0x00000017,0x00000006,0x00000003,0x00040020,0x00000018,
    0x00000001,0x00000017,0x0004003b,0x00000018,0x00000019,0x00000001,0x0004002b,0x00000006,
    0x0000001b,0x3f800000,0x00040020,0x00000021,0x00000003,0x00000007,0x0004003b,0x00000021,
    0x00000023,0x00000003,0x0004002b,0x0000000e,0x00000024,0x00000001,0x00040020,0x00000025,
    0x00000009,0x00000007,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,0x000200f8,
    0x00000005,0x00050041,0x00000014,0x00000015,0x00000013,0x0000000f,0x0004003d,0x00000010,
    0x00000016,0x00000015,0x0004003d,0x00000017,0x0000001a,0x00000019,0x00050051,0x00000006,
    0x0000001c,0x0000001a,0x00000000,0x00050051,0x00000006,0x0000001d,0x0000001a,0x00000001,
    0x00050051,0x00000006,0x0000001e,0x0000001a,0x00000002,0x00070050,0x00000007,0x0000001f,
    0x0000001c,0x0000001d,0x0000001e,0x0000001b,0x00050091,0x00000007,0x00000020,0x00000016,
    0x0000001f,0x00050041,0x00000021,0x00000022,0x0000000d,0x0000000f,0x0003003e,0x00000022,
    0x00000020,0x00050041,0x00000025,0x00000026,0x00000013,0x00000024,0x0004003d,0x00000007,
    0x00000027,0x00000026,0x0003003e,0x00000023,0x00000027,0x000100fd,0x00010038,
};

// Grid vertex shader: push constant MVP, fixed gray color
static const uint32_t gridVertSpv[] = {
    0x07230203,0x00010000,0x000d000a,0x00000024,0x00000000,0x00020011,0x00000001,0x0006000b,
    0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000001,
    0x0008000f,0x00000000,0x00000004,0x6e69616d,0x00000000,0x0000000d,0x00000012,0x0000001c,
    0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,0x00000000,0x00060005,
    0x0000000b,0x505f6c67,0x65567265,0x78657472,0x00000000,0x00060006,0x0000000b,0x00000000,
    0x505f6c67,0x7469736f,0x006e6f69,0x00030005,0x0000000d,0x00000000,0x00050005,0x0000000f,
    0x68737550,0x736e6f43,0x00000074,0x00040006,0x0000000f,0x00000000,0x0070766d,0x00030005,
    0x00000011,0x00006370,0x00040005,0x00000012,0x6f506e69,0x00000073,0x00050005,0x0000001c,
    0x4374756f,0x726f6c6f,0x00000000,0x00050048,0x0000000b,0x00000000,0x0000000b,0x00000000,
    0x00030047,0x0000000b,0x00000002,0x00040048,0x0000000f,0x00000000,0x00000005,0x00050048,
    0x0000000f,0x00000000,0x00000023,0x00000000,0x00050048,0x0000000f,0x00000000,0x00000007,
    0x00000010,0x00030047,0x0000000f,0x00000002,0x00040047,0x00000012,0x0000001e,0x00000000,
    0x00040047,0x0000001c,0x0000001e,0x00000000,0x00020013,0x00000002,0x00030021,0x00000003,
    0x00000002,0x00030016,0x00000006,0x00000020,0x00040017,0x00000007,0x00000006,0x00000004,
    0x0003001e,0x0000000b,0x00000007,0x00040020,0x0000000c,0x00000003,0x0000000b,0x0004003b,
    0x0000000c,0x0000000d,0x00000003,0x00040015,0x0000000e,0x00000020,0x00000001,0x00040018,
    0x00000010,0x00000007,0x00000004,0x0003001e,0x0000000f,0x00000010,0x00040020,0x00000014,
    0x00000009,0x0000000f,0x0004003b,0x00000014,0x00000011,0x00000009,0x0004002b,0x0000000e,
    0x00000013,0x00000000,0x00040020,0x00000015,0x00000009,0x00000010,0x00040017,0x00000018,
    0x00000006,0x00000003,0x00040020,0x00000019,0x00000001,0x00000018,0x0004003b,0x00000019,
    0x00000012,0x00000001,0x0004002b,0x00000006,0x0000001a,0x3f800000,0x00040020,0x0000001b,
    0x00000003,0x00000007,0x0004003b,0x0000001b,0x0000001c,0x00000003,0x0004002b,0x00000006,
    0x0000001d,0x3e4ccccd,0x0004002b,0x00000006,0x0000001e,0x3e99999a,0x00050036,0x00000002,
    0x00000004,0x00000000,0x00000003,0x000200f8,0x00000005,0x00050041,0x00000015,0x00000016,
    0x00000011,0x00000013,0x0004003d,0x00000010,0x00000017,0x00000016,0x0004003d,0x00000018,
    0x00000020,0x00000012,0x00050051,0x00000006,0x00000021,0x00000020,0x00000000,0x00050051,
    0x00000006,0x00000022,0x00000020,0x00000001,0x00050051,0x00000006,0x00000023,0x00000020,
    0x00000002,0x00070050,0x00000007,0x0000001f,0x00000021,0x00000022,0x00000023,0x0000001a,
    0x00050091,0x00000007,0x00000009,0x00000017,0x0000001f,0x00050041,0x0000001b,0x0000000a,
    0x0000000d,0x00000013,0x0003003e,0x0000000a,0x00000009,0x00070050,0x00000007,0x00000008,
    0x0000001d,0x0000001e,0x0000001d,0x0000001a,0x0003003e,0x0000001c,0x00000008,0x000100fd,
    0x00010038,
};

// Grid fragment shader: pass-through vertex colour. Same `uLinearize` rule as
// the cube FS: the grid colour is authored display-referred, so it must be
// decoded when the attachment will encode on write -- otherwise the grid
// brightens on an `_SRGB` swapchain while the textured cube stays put.
//
// GLSL source (regenerate via `glslangValidator -V grid.frag -o grid_frag.spv`):
//   #version 450
//   layout(constant_id = 0) const bool uLinearize = false;
//   layout(location = 0) in vec4 inColor;
//   layout(location = 0) out vec4 outColor;
//   void main() {
//       vec3 col = inColor.rgb;
//       if (uLinearize) {
//           col = mix(pow((col + 0.055) / 1.055, vec3(2.4)),
//                     col / 12.92,
//                     lessThanEqual(col, vec3(0.04045)));
//       }
//       outColor = vec4(col, inColor.a);
//   }
static const uint32_t gridFragSpv[] = {
    0x07230203,0x00010000,0x0008000b,0x00000033,0x00000000,0x00020011,
    0x00000001,0x0006000b,0x00000001,0x4c534c47,0x6474732e,0x3035342e,
    0x00000000,0x0003000e,0x00000000,0x00000001,0x0007000f,0x00000004,
    0x00000004,0x6e69616d,0x00000000,0x0000000c,0x00000028,0x00030010,
    0x00000004,0x00000007,0x00030003,0x00000002,0x000001c2,0x00040005,
    0x00000004,0x6e69616d,0x00000000,0x00030005,0x00000009,0x006c6f63,
    0x00040005,0x0000000c,0x6f436e69,0x00726f6c,0x00050005,0x00000010,
    0x6e694c75,0x69726165,0x0000657a,0x00050005,0x00000028,0x4374756f,
    0x726f6c6f,0x00000000,0x00040047,0x0000000c,0x0000001e,0x00000000,
    0x00040047,0x00000010,0x00000001,0x00000000,0x00040047,0x00000028,
    0x0000001e,0x00000000,0x00020013,0x00000002,0x00030021,0x00000003,
    0x00000002,0x00030016,0x00000006,0x00000020,0x00040017,0x00000007,
    0x00000006,0x00000003,0x00040020,0x00000008,0x00000007,0x00000007,
    0x00040017,0x0000000a,0x00000006,0x00000004,0x00040020,0x0000000b,
    0x00000001,0x0000000a,0x0004003b,0x0000000b,0x0000000c,0x00000001,
    0x00020014,0x0000000f,0x00030031,0x0000000f,0x00000010,0x0004002b,
    0x00000006,0x00000014,0x3d6147ae,0x0004002b,0x00000006,0x00000017,
    0x3f870a3d,0x0004002b,0x00000006,0x0000001a,0x4019999a,0x0006002c,
    0x00000007,0x0000001b,0x0000001a,0x0000001a,0x0000001a,0x0004002b,
    0x00000006,0x0000001e,0x414eb852,0x0004002b,0x00000006,0x00000022,
    0x3d25aee6,0x0006002c,0x00000007,0x00000023,0x00000022,0x00000022,
    0x00000022,0x00040017,0x00000024,0x0000000f,0x00000003,0x00040020,
    0x00000027,0x00000003,0x0000000a,0x0004003b,0x00000027,0x00000028,
    0x00000003,0x00040015,0x0000002a,0x00000020,0x00000000,0x0004002b,
    0x0000002a,0x0000002b,0x00000003,0x00040020,0x0000002c,0x00000001,
    0x00000006,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,
    0x000200f8,0x00000005,0x0004003b,0x00000008,0x00000009,0x00000007,
    0x0004003d,0x0000000a,0x0000000d,0x0000000c,0x0008004f,0x00000007,
    0x0000000e,0x0000000d,0x0000000d,0x00000000,0x00000001,0x00000002,
    0x0003003e,0x00000009,0x0000000e,0x000300f7,0x00000012,0x00000000,
    0x000400fa,0x00000010,0x00000011,0x00000012,0x000200f8,0x00000011,
    0x0004003d,0x00000007,0x00000013,0x00000009,0x00060050,0x00000007,
    0x00000015,0x00000014,0x00000014,0x00000014,0x00050081,0x00000007,
    0x00000016,0x00000013,0x00000015,0x00060050,0x00000007,0x00000018,
    0x00000017,0x00000017,0x00000017,0x00050088,0x00000007,0x00000019,
    0x00000016,0x00000018,0x0007000c,0x00000007,0x0000001c,0x00000001,
    0x0000001a,0x00000019,0x0000001b,0x0004003d,0x00000007,0x0000001d,
    0x00000009,0x00060050,0x00000007,0x0000001f,0x0000001e,0x0000001e,
    0x0000001e,0x00050088,0x00000007,0x00000020,0x0000001d,0x0000001f,
    0x0004003d,0x00000007,0x00000021,0x00000009,0x000500bc,0x00000024,
    0x00000025,0x00000021,0x00000023,0x000600a9,0x00000007,0x00000026,
    0x00000025,0x00000020,0x0000001c,0x0003003e,0x00000009,0x00000026,
    0x000200f9,0x00000012,0x000200f8,0x00000012,0x0004003d,0x00000007,
    0x00000029,0x00000009,0x00050041,0x0000002c,0x0000002d,0x0000000c,
    0x0000002b,0x0004003d,0x00000006,0x0000002e,0x0000002d,0x00050051,
    0x00000006,0x0000002f,0x00000029,0x00000000,0x00050051,0x00000006,
    0x00000030,0x00000029,0x00000001,0x00050051,0x00000006,0x00000031,
    0x00000029,0x00000002,0x00070050,0x0000000a,0x00000032,0x0000002f,
    0x00000030,0x00000031,0x0000002e,0x0003003e,0x00000028,0x00000032,
    0x000100fd,0x00010038,
};

// Textured cube vertex shader: push constants (MVP + model), outputs UV/normal/tangent
static const uint32_t cubeTexturedVertSpv[] = {
    0x07230203,0x00010000,0x0008000b,0x00000043,0x00000000,0x00020011,
    0x00000001,0x0006000b,0x00000001,0x4c534c47,0x6474732e,0x3035342e,
    0x00000000,0x0003000e,0x00000000,0x00000001,0x000e000f,0x00000000,
    0x00000004,0x6e69616d,0x00000000,0x0000000d,0x00000019,0x00000025,
    0x00000027,0x00000037,0x00000039,0x0000003c,0x0000003e,0x00000042,
    0x00030003,0x00000002,0x000001c2,0x00040005,0x00000004,0x6e69616d,
    0x00000000,0x00060005,0x0000000b,0x505f6c67,0x65567265,0x78657472,
    0x00000000,0x00060006,0x0000000b,0x00000000,0x505f6c67,0x7469736f,
    0x006e6f69,0x00070006,0x0000000b,0x00000001,0x505f6c67,0x746e696f,
    0x657a6953,0x00000000,0x00070006,0x0000000b,0x00000002,0x435f6c67,
    0x4470696c,0x61747369,0x0065636e,0x00070006,0x0000000b,0x00000003,
    0x435f6c67,0x446c6c75,0x61747369,0x0065636e,0x00030005,0x0000000d,
    0x00000000,0x00060005,0x00000011,0x68737550,0x736e6f43,0x746e6174,
    0x00000073,0x00040006,0x00000011,0x00000000,0x0070766d,0x00050006,
    0x00000011,0x00000001,0x65646f6d,0x0000006c,0x00030005,0x00000013,
    0x00000000,0x00050005,0x00000019,0x6f506e69,0x69746973,0x00006e6f,
    0x00040005,0x00000025,0x67617266,0x00005655,0x00040005,0x00000027,
    0x56556e69,0x00000000,0x00050005,0x0000002b,0x6d726f6e,0x614d6c61,
    0x00000074,0x00060005,0x00000037,0x67617266,0x6c726f57,0x726f4e64,
    0x006c616d,0x00050005,0x00000039,0x6f4e6e69,0x6c616d72,0x00000000,
    0x00070005,0x0000003c,0x67617266,0x6c726f57,0x6e615464,0x746e6567,
    0x00000000,0x00050005,0x0000003e,0x61546e69,0x6e65676e,0x00000074,
    0x00040005,0x00000042,0x6f436e69,0x00726f6c,0x00030047,0x0000000b,
    0x00000002,0x00050048,0x0000000b,0x00000000,0x0000000b,0x00000000,
    0x00050048,0x0000000b,0x00000001,0x0000000b,0x00000001,0x00050048,
    0x0000000b,0x00000002,0x0000000b,0x00000003,0x00050048,0x0000000b,
    0x00000003,0x0000000b,0x00000004,0x00030047,0x00000011,0x00000002,
    0x00040048,0x00000011,0x00000000,0x00000005,0x00050048,0x00000011,
    0x00000000,0x00000007,0x00000010,0x00050048,0x00000011,0x00000000,
    0x00000023,0x00000000,0x00040048,0x00000011,0x00000001,0x00000005,
    0x00050048,0x00000011,0x00000001,0x00000007,0x00000010,0x00050048,
    0x00000011,0x00000001,0x00000023,0x00000040,0x00040047,0x00000019,
    0x0000001e,0x00000000,0x00040047,0x00000025,0x0000001e,0x00000000,
    0x00040047,0x00000027,0x0000001e,0x00000002,0x00040047,0x00000037,
    0x0000001e,0x00000001,0x00040047,0x00000039,0x0000001e,0x00000003,
    0x00040047,0x0000003c,0x0000001e,0x00000002,0x00040047,0x0000003e,
    0x0000001e,0x00000004,0x00040047,0x00000042,0x0000001e,0x00000001,
    0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,
    0x00000006,0x00000020,0x00040017,0x00000007,0x00000006,0x00000004,
    0x00040015,0x00000008,0x00000020,0x00000000,0x0004002b,0x00000008,
    0x00000009,0x00000001,0x0004001c,0x0000000a,0x00000006,0x00000009,
    0x0006001e,0x0000000b,0x00000007,0x00000006,0x0000000a,0x0000000a,
    0x00040020,0x0000000c,0x00000003,0x0000000b,0x0004003b,0x0000000c,
    0x0000000d,0x00000003,0x00040015,0x0000000e,0x00000020,0x00000001,
    0x0004002b,0x0000000e,0x0000000f,0x00000000,0x00040018,0x00000010,
    0x00000007,0x00000004,0x0004001e,0x00000011,0x00000010,0x00000010,
    0x00040020,0x00000012,0x00000009,0x00000011,0x0004003b,0x00000012,
    0x00000013,0x00000009,0x00040020,0x00000014,0x00000009,0x00000010,
    0x00040017,0x00000017,0x00000006,0x00000003,0x00040020,0x00000018,
    0x00000001,0x00000017,0x0004003b,0x00000018,0x00000019,0x00000001,
    0x0004002b,0x00000006,0x0000001b,0x3f800000,0x00040020,0x00000021,
    0x00000003,0x00000007,0x00040017,0x00000023,0x00000006,0x00000002,
    0x00040020,0x00000024,0x00000003,0x00000023,0x0004003b,0x00000024,
    0x00000025,0x00000003,0x00040020,0x00000026,0x00000001,0x00000023,
    0x0004003b,0x00000026,0x00000027,0x00000001,0x00040018,0x00000029,
    0x00000017,0x00000003,0x00040020,0x0000002a,0x00000007,0x00000029,
    0x0004002b,0x0000000e,0x0000002c,0x00000001,0x00040020,0x00000036,
    0x00000003,0x00000017,0x0004003b,0x00000036,0x00000037,0x00000003,
    0x0004003b,0x00000018,0x00000039,0x00000001,0x0004003b,0x00000036,
    0x0000003c,0x00000003,0x0004003b,0x00000018,0x0000003e,0x00000001,
    0x00040020,0x00000041,0x00000001,0x00000007,0x0004003b,0x00000041,
    0x00000042,0x00000001,0x00050036,0x00000002,0x00000004,0x00000000,
    0x00000003,0x000200f8,0x00000005,0x0004003b,0x0000002a,0x0000002b,
    0x00000007,0x00050041,0x00000014,0x00000015,0x00000013,0x0000000f,
    0x0004003d,0x00000010,0x00000016,0x00000015,0x0004003d,0x00000017,
    0x0000001a,0x00000019,0x00050051,0x00000006,0x0000001c,0x0000001a,
    0x00000000,0x00050051,0x00000006,0x0000001d,0x0000001a,0x00000001,
    0x00050051,0x00000006,0x0000001e,0x0000001a,0x00000002,0x00070050,
    0x00000007,0x0000001f,0x0000001c,0x0000001d,0x0000001e,0x0000001b,
    0x00050091,0x00000007,0x00000020,0x00000016,0x0000001f,0x00050041,
    0x00000021,0x00000022,0x0000000d,0x0000000f,0x0003003e,0x00000022,
    0x00000020,0x0004003d,0x00000023,0x00000028,0x00000027,0x0003003e,
    0x00000025,0x00000028,0x00050041,0x00000014,0x0000002d,0x00000013,
    0x0000002c,0x0004003d,0x00000010,0x0000002e,0x0000002d,0x00050051,
    0x00000007,0x0000002f,0x0000002e,0x00000000,0x0008004f,0x00000017,
    0x00000030,0x0000002f,0x0000002f,0x00000000,0x00000001,0x00000002,
    0x00050051,0x00000007,0x00000031,0x0000002e,0x00000001,0x0008004f,
    0x00000017,0x00000032,0x00000031,0x00000031,0x00000000,0x00000001,
    0x00000002,0x00050051,0x00000007,0x00000033,0x0000002e,0x00000002,
    0x0008004f,0x00000017,0x00000034,0x00000033,0x00000033,0x00000000,
    0x00000001,0x00000002,0x00060050,0x00000029,0x00000035,0x00000030,
    0x00000032,0x00000034,0x0003003e,0x0000002b,0x00000035,0x0004003d,
    0x00000029,0x00000038,0x0000002b,0x0004003d,0x00000017,0x0000003a,
    0x00000039,0x00050091,0x00000017,0x0000003b,0x00000038,0x0000003a,
    0x0003003e,0x00000037,0x0000003b,0x0004003d,0x00000029,0x0000003d,
    0x0000002b,0x0004003d,0x00000017,0x0000003f,0x0000003e,0x00050091,
    0x00000017,0x00000040,0x0000003d,0x0000003f,0x0003003e,0x0000003c,
    0x00000040,0x000100fd,0x00010038,
};

// Textured cube fragment shader: lighting matches cube_handle_gl_macos /
// cube_handle_metal_macos — lightDir = normalize(0.3, 0.5, 1.0), 0.8·diffuse,
// 0.3 + 0.15·ao ambient.
//
// ADR-021 / INV-4.6: the `uLinearize` specialization constant (SpecId 0) adds
// the standard sRGB EOTF to the emitted colour. The basecolor/AO textures are
// DISPLAY-REFERRED (VK_FORMAT_R8G8B8A8_UNORM). The colour swapchain is `_SRGB`
// (dxr::ChooseColorSwapchainFormat), whose attachment encodes on write, so
// emitting those numbers raw would encode them twice (washed out). Decoding
// here makes the round-trip an identity. Specialized at pipeline-creation time
// from dxr::RenderSceneLinear(); see color_policy.h. Same rule as the Windows
// VK cube apps (#1650).
//
// GLSL source (regenerate via `glslangValidator -V cube.frag -o cube_frag.spv`):
//   #version 450
//   layout(constant_id = 0) const bool uLinearize = false;
//   layout(set = 0, binding = 0) uniform sampler2D uBasecolorTex;
//   layout(set = 0, binding = 1) uniform sampler2D uNormalTex;
//   layout(set = 0, binding = 2) uniform sampler2D uAOTex;
//   layout(location = 0) in vec2 fragUV;
//   layout(location = 1) in vec3 fragWorldNormal;
//   layout(location = 2) in vec3 fragWorldTangent;
//   layout(location = 0) out vec4 outColor;
//   void main() {
//       vec3 baseColor = texture(uBasecolorTex, fragUV).rgb;
//       vec3 normalMap = texture(uNormalTex, fragUV).rgb * 2.0 - 1.0;
//       float ao = texture(uAOTex, fragUV).r;
//       vec3 N = normalize(fragWorldNormal);
//       vec3 T = normalize(fragWorldTangent);
//       vec3 B = cross(N, T);
//       mat3 TBN = mat3(T, B, N);
//       vec3 normal = normalize(TBN * normalMap);
//       vec3 lightDir = normalize(vec3(0.3, 0.5, 1.0));
//       float diffuse = max(dot(normal, lightDir), 0.0) * 0.8 * ao;
//       float ambient = 0.3 + 0.15 * ao;
//       vec3 col = baseColor * (diffuse + ambient);
//       if (uLinearize) {
//           col = mix(pow((col + 0.055) / 1.055, vec3(2.4)),
//                     col / 12.92,
//                     lessThanEqual(col, vec3(0.04045)));
//       }
//       outColor = vec4(col, 1.0);
//   }
static const uint32_t cubeTexturedFragSpv[] = {
    0x07230203,0x00010000,0x0008000b,0x00000089,0x00000000,0x00020011,
    0x00000001,0x0006000b,0x00000001,0x4c534c47,0x6474732e,0x3035342e,
    0x00000000,0x0003000e,0x00000000,0x00000001,0x0009000f,0x00000004,
    0x00000004,0x6e69616d,0x00000000,0x00000011,0x0000002c,0x00000030,
    0x00000083,0x00030010,0x00000004,0x00000007,0x00030003,0x00000002,
    0x000001c2,0x00040005,0x00000004,0x6e69616d,0x00000000,0x00050005,
    0x00000009,0x65736162,0x6f6c6f43,0x00000072,0x00060005,0x0000000d,
    0x73614275,0x6c6f6365,0x6554726f,0x00000078,0x00040005,0x00000011,
    0x67617266,0x00005655,0x00050005,0x00000016,0x6d726f6e,0x614d6c61,
    0x00000070,0x00050005,0x00000017,0x726f4e75,0x546c616d,0x00007865,
    0x00030005,0x00000022,0x00006f61,0x00040005,0x00000023,0x544f4175,
    0x00007865,0x00030005,0x0000002a,0x0000004e,0x00060005,0x0000002c,
    0x67617266,0x6c726f57,0x726f4e64,0x006c616d,0x00030005,0x0000002f,
    0x00000054,0x00070005,0x00000030,0x67617266,0x6c726f57,0x6e615464,
    0x746e6567,0x00000000,0x00030005,0x00000033,0x00000042,0x00030005,
    0x00000039,0x004e4254,0x00040005,0x0000004b,0x6d726f6e,0x00006c61,
    0x00050005,0x00000050,0x6867696c,0x72694474,0x00000000,0x00040005,
    0x00000055,0x66666964,0x00657375,0x00040005,0x0000005e,0x69626d61,
    0x00746e65,0x00030005,0x00000064,0x006c6f63,0x00050005,0x0000006b,
    0x6e694c75,0x69726165,0x0000657a,0x00050005,0x00000083,0x4374756f,
    0x726f6c6f,0x00000000,0x00040047,0x0000000d,0x00000021,0x00000000,
    0x00040047,0x0000000d,0x00000022,0x00000000,0x00040047,0x00000011,
    0x0000001e,0x00000000,0x00040047,0x00000017,0x00000021,0x00000001,
    0x00040047,0x00000017,0x00000022,0x00000000,0x00040047,0x00000023,
    0x00000021,0x00000002,0x00040047,0x00000023,0x00000022,0x00000000,
    0x00040047,0x0000002c,0x0000001e,0x00000001,0x00040047,0x00000030,
    0x0000001e,0x00000002,0x00040047,0x0000006b,0x00000001,0x00000000,
    0x00040047,0x00000083,0x0000001e,0x00000000,0x00020013,0x00000002,
    0x00030021,0x00000003,0x00000002,0x00030016,0x00000006,0x00000020,
    0x00040017,0x00000007,0x00000006,0x00000003,0x00040020,0x00000008,
    0x00000007,0x00000007,0x00090019,0x0000000a,0x00000006,0x00000001,
    0x00000000,0x00000000,0x00000000,0x00000001,0x00000000,0x0003001b,
    0x0000000b,0x0000000a,0x00040020,0x0000000c,0x00000000,0x0000000b,
    0x0004003b,0x0000000c,0x0000000d,0x00000000,0x00040017,0x0000000f,
    0x00000006,0x00000002,0x00040020,0x00000010,0x00000001,0x0000000f,
    0x0004003b,0x00000010,0x00000011,0x00000001,0x00040017,0x00000013,
    0x00000006,0x00000004,0x0004003b,0x0000000c,0x00000017,0x00000000,
    0x0004002b,0x00000006,0x0000001c,0x40000000,0x0004002b,0x00000006,
    0x0000001e,0x3f800000,0x00040020,0x00000021,0x00000007,0x00000006,
    0x0004003b,0x0000000c,0x00000023,0x00000000,0x00040015,0x00000027,
    0x00000020,0x00000000,0x0004002b,0x00000027,0x00000028,0x00000000,
    0x00040020,0x0000002b,0x00000001,0x00000007,0x0004003b,0x0000002b,
    0x0000002c,0x00000001,0x0004003b,0x0000002b,0x00000030,0x00000001,
    0x00040018,0x00000037,0x00000007,0x00000003,0x00040020,0x00000038,
    0x00000007,0x00000037,0x0004002b,0x00000006,0x0000003d,0x00000000,
    0x0004002b,0x00000006,0x00000051,0x3e84b0b0,0x0004002b,0x00000006,
    0x00000052,0x3edd267b,0x0004002b,0x00000006,0x00000053,0x3f5d267b,
    0x0006002c,0x00000007,0x00000054,0x00000051,0x00000052,0x00000053,
    0x0004002b,0x00000006,0x0000005a,0x3f4ccccd,0x0004002b,0x00000006,
    0x0000005f,0x3e99999a,0x0004002b,0x00000006,0x00000060,0x3e19999a,
    0x00020014,0x0000006a,0x00030031,0x0000006a,0x0000006b,0x0004002b,
    0x00000006,0x0000006f,0x3d6147ae,0x0004002b,0x00000006,0x00000072,
    0x3f870a3d,0x0004002b,0x00000006,0x00000075,0x4019999a,0x0006002c,
    0x00000007,0x00000076,0x00000075,0x00000075,0x00000075,0x0004002b,
    0x00000006,0x00000079,0x414eb852,0x0004002b,0x00000006,0x0000007d,
    0x3d25aee6,0x0006002c,0x00000007,0x0000007e,0x0000007d,0x0000007d,
    0x0000007d,0x00040017,0x0000007f,0x0000006a,0x00000003,0x00040020,
    0x00000082,0x00000003,0x00000013,0x0004003b,0x00000082,0x00000083,
    0x00000003,0x00050036,0x00000002,0x00000004,0x00000000,0x00000003,
    0x000200f8,0x00000005,0x0004003b,0x00000008,0x00000009,0x00000007,
    0x0004003b,0x00000008,0x00000016,0x00000007,0x0004003b,0x00000021,
    0x00000022,0x00000007,0x0004003b,0x00000008,0x0000002a,0x00000007,
    0x0004003b,0x00000008,0x0000002f,0x00000007,0x0004003b,0x00000008,
    0x00000033,0x00000007,0x0004003b,0x00000038,0x00000039,0x00000007,
    0x0004003b,0x00000008,0x0000004b,0x00000007,0x0004003b,0x00000008,
    0x00000050,0x00000007,0x0004003b,0x00000021,0x00000055,0x00000007,
    0x0004003b,0x00000021,0x0000005e,0x00000007,0x0004003b,0x00000008,
    0x00000064,0x00000007,0x0004003d,0x0000000b,0x0000000e,0x0000000d,
    0x0004003d,0x0000000f,0x00000012,0x00000011,0x00050057,0x00000013,
    0x00000014,0x0000000e,0x00000012,0x0008004f,0x00000007,0x00000015,
    0x00000014,0x00000014,0x00000000,0x00000001,0x00000002,0x0003003e,
    0x00000009,0x00000015,0x0004003d,0x0000000b,0x00000018,0x00000017,
    0x0004003d,0x0000000f,0x00000019,0x00000011,0x00050057,0x00000013,
    0x0000001a,0x00000018,0x00000019,0x0008004f,0x00000007,0x0000001b,
    0x0000001a,0x0000001a,0x00000000,0x00000001,0x00000002,0x0005008e,
    0x00000007,0x0000001d,0x0000001b,0x0000001c,0x00060050,0x00000007,
    0x0000001f,0x0000001e,0x0000001e,0x0000001e,0x00050083,0x00000007,
    0x00000020,0x0000001d,0x0000001f,0x0003003e,0x00000016,0x00000020,
    0x0004003d,0x0000000b,0x00000024,0x00000023,0x0004003d,0x0000000f,
    0x00000025,0x00000011,0x00050057,0x00000013,0x00000026,0x00000024,
    0x00000025,0x00050051,0x00000006,0x00000029,0x00000026,0x00000000,
    0x0003003e,0x00000022,0x00000029,0x0004003d,0x00000007,0x0000002d,
    0x0000002c,0x0006000c,0x00000007,0x0000002e,0x00000001,0x00000045,
    0x0000002d,0x0003003e,0x0000002a,0x0000002e,0x0004003d,0x00000007,
    0x00000031,0x00000030,0x0006000c,0x00000007,0x00000032,0x00000001,
    0x00000045,0x00000031,0x0003003e,0x0000002f,0x00000032,0x0004003d,
    0x00000007,0x00000034,0x0000002a,0x0004003d,0x00000007,0x00000035,
    0x0000002f,0x0007000c,0x00000007,0x00000036,0x00000001,0x00000044,
    0x00000034,0x00000035,0x0003003e,0x00000033,0x00000036,0x0004003d,
    0x00000007,0x0000003a,0x0000002f,0x0004003d,0x00000007,0x0000003b,
    0x00000033,0x0004003d,0x00000007,0x0000003c,0x0000002a,0x00050051,
    0x00000006,0x0000003e,0x0000003a,0x00000000,0x00050051,0x00000006,
    0x0000003f,0x0000003a,0x00000001,0x00050051,0x00000006,0x00000040,
    0x0000003a,0x00000002,0x00050051,0x00000006,0x00000041,0x0000003b,
    0x00000000,0x00050051,0x00000006,0x00000042,0x0000003b,0x00000001,
    0x00050051,0x00000006,0x00000043,0x0000003b,0x00000002,0x00050051,
    0x00000006,0x00000044,0x0000003c,0x00000000,0x00050051,0x00000006,
    0x00000045,0x0000003c,0x00000001,0x00050051,0x00000006,0x00000046,
    0x0000003c,0x00000002,0x00060050,0x00000007,0x00000047,0x0000003e,
    0x0000003f,0x00000040,0x00060050,0x00000007,0x00000048,0x00000041,
    0x00000042,0x00000043,0x00060050,0x00000007,0x00000049,0x00000044,
    0x00000045,0x00000046,0x00060050,0x00000037,0x0000004a,0x00000047,
    0x00000048,0x00000049,0x0003003e,0x00000039,0x0000004a,0x0004003d,
    0x00000037,0x0000004c,0x00000039,0x0004003d,0x00000007,0x0000004d,
    0x00000016,0x00050091,0x00000007,0x0000004e,0x0000004c,0x0000004d,
    0x0006000c,0x00000007,0x0000004f,0x00000001,0x00000045,0x0000004e,
    0x0003003e,0x0000004b,0x0000004f,0x0003003e,0x00000050,0x00000054,
    0x0004003d,0x00000007,0x00000056,0x0000004b,0x0004003d,0x00000007,
    0x00000057,0x00000050,0x00050094,0x00000006,0x00000058,0x00000056,
    0x00000057,0x0007000c,0x00000006,0x00000059,0x00000001,0x00000028,
    0x00000058,0x0000003d,0x00050085,0x00000006,0x0000005b,0x00000059,
    0x0000005a,0x0004003d,0x00000006,0x0000005c,0x00000022,0x00050085,
    0x00000006,0x0000005d,0x0000005b,0x0000005c,0x0003003e,0x00000055,
    0x0000005d,0x0004003d,0x00000006,0x00000061,0x00000022,0x00050085,
    0x00000006,0x00000062,0x00000060,0x00000061,0x00050081,0x00000006,
    0x00000063,0x0000005f,0x00000062,0x0003003e,0x0000005e,0x00000063,
    0x0004003d,0x00000007,0x00000065,0x00000009,0x0004003d,0x00000006,
    0x00000066,0x00000055,0x0004003d,0x00000006,0x00000067,0x0000005e,
    0x00050081,0x00000006,0x00000068,0x00000066,0x00000067,0x0005008e,
    0x00000007,0x00000069,0x00000065,0x00000068,0x0003003e,0x00000064,
    0x00000069,0x000300f7,0x0000006d,0x00000000,0x000400fa,0x0000006b,
    0x0000006c,0x0000006d,0x000200f8,0x0000006c,0x0004003d,0x00000007,
    0x0000006e,0x00000064,0x00060050,0x00000007,0x00000070,0x0000006f,
    0x0000006f,0x0000006f,0x00050081,0x00000007,0x00000071,0x0000006e,
    0x00000070,0x00060050,0x00000007,0x00000073,0x00000072,0x00000072,
    0x00000072,0x00050088,0x00000007,0x00000074,0x00000071,0x00000073,
    0x0007000c,0x00000007,0x00000077,0x00000001,0x0000001a,0x00000074,
    0x00000076,0x0004003d,0x00000007,0x00000078,0x00000064,0x00060050,
    0x00000007,0x0000007a,0x00000079,0x00000079,0x00000079,0x00050088,
    0x00000007,0x0000007b,0x00000078,0x0000007a,0x0004003d,0x00000007,
    0x0000007c,0x00000064,0x000500bc,0x0000007f,0x00000080,0x0000007c,
    0x0000007e,0x000600a9,0x00000007,0x00000081,0x00000080,0x0000007b,
    0x00000077,0x0003003e,0x00000064,0x00000081,0x000200f9,0x0000006d,
    0x000200f8,0x0000006d,0x0004003d,0x00000007,0x00000084,0x00000064,
    0x00050051,0x00000006,0x00000085,0x00000084,0x00000000,0x00050051,
    0x00000006,0x00000086,0x00000084,0x00000001,0x00050051,0x00000006,
    0x00000087,0x00000084,0x00000002,0x00070050,0x00000013,0x00000088,
    0x00000085,0x00000086,0x00000087,0x0000001e,0x0003003e,0x00000083,
    0x00000088,0x000100fd,0x00010038,
};

// ============================================================================
// Vulkan renderer structures (same as cube_vk_macos)
// ============================================================================

struct CubeVertex { float pos[3]; float color[4]; float uv[2]; float normal[3]; float tangent[3]; };
struct GridVertex { float pos[3]; };

struct SwapchainFramebuffers {
    std::vector<VkImageView> colorViews;
    std::vector<VkImageView> depthViews;
    std::vector<VkFramebuffer> framebuffers;
    VkImage depthImage = VK_NULL_HANDLE;
    VkDeviceMemory depthMemory = VK_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct VkRenderer {
    VkDevice device = VK_NULL_HANDLE;
    VkQueue graphicsQueue = VK_NULL_HANDLE;
    VkRenderPass renderPass = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;       // grid: push constants only (64 bytes)
    VkPipelineLayout cubePipelineLayout = VK_NULL_HANDLE;   // textured cube: descriptor set + push constants (128 bytes)
    VkPipeline cubePipeline = VK_NULL_HANDLE;
    VkPipeline gridPipeline = VK_NULL_HANDLE;
    VkPipeline cursorPipeline = VK_NULL_HANDLE; // XR_DXR_cursor_depth sprite: lines, depth test off
    VkBuffer cursorVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory cursorVertexMemory = VK_NULL_HANDLE;
    int cursorVertexCount = 0;
    VkBuffer cubeVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory cubeVertexMemory = VK_NULL_HANDLE;
    VkBuffer cubeIndexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory cubeIndexMemory = VK_NULL_HANDLE;
    VkBuffer gridVertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory gridVertexMemory = VK_NULL_HANDLE;
    int gridVertexCount = 0;
    VkCommandPool commandPool = VK_NULL_HANDLE; // init-time uploads only
    // INV-4.10 / #1917: N frames in flight, ONE vkQueueSubmit per frame, never
    // a wait on the frame just submitted. Owns the per-frame command buffers
    // and fences (and the blocking one-off path, submitImmediate()).
    dxr::VkFrameRing ring;
    float cubeRotation = 0.0f;

    // ADR-021 / INV-4.6: does this renderer emit SCENE-LINEAR? Latched once, at
    // InitializeVkRenderer(), from dxr::RenderSceneLinear() -- the pipelines bake
    // the matching `uLinearize` specialization constant, so the per-frame clear
    // colour must follow the SAME latched decision rather than re-reading the
    // environment and drifting out of step with the baked shaders.
    bool sceneLinear = false;
    SwapchainFramebuffers swapchainFBs;
    VkRenderPass renderPassLoad = VK_NULL_HANDLE;
    // Texture resources
    VkImage texImages[3] = {};          // basecolor, normal, AO
    VkDeviceMemory texMemory[3] = {};
    VkImageView texViews[3] = {};
    VkSampler texSampler = VK_NULL_HANDLE;
    VkDescriptorSetLayout descriptorSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSet = VK_NULL_HANDLE;
    bool texturesLoaded = false;
};

// ============================================================================
// Texture path helper
// ============================================================================

static std::string GetTextureDir() {
    char pathBuf[4096];
    uint32_t pathSize = sizeof(pathBuf);
    if (_NSGetExecutablePath(pathBuf, &pathSize) == 0) {
        // Find last '/' to get directory
        char* lastSlash = strrchr(pathBuf, '/');
        if (lastSlash) *lastSlash = '\0';
        return std::string(pathBuf) + "/textures/";
    }
    return "textures/";
}

// ============================================================================
// Vulkan helpers (same as cube_vk_macos)
// ============================================================================

static uint32_t FindMemoryType(VkPhysicalDevice physDevice, uint32_t typeFilter, VkMemoryPropertyFlags properties) {
    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(physDevice, &memProps);
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((typeFilter & (1 << i)) && (memProps.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    return UINT32_MAX;
}

static bool CreateBuffer(VkDevice device, VkPhysicalDevice physDevice, VkDeviceSize size,
    VkBufferUsageFlags usage, VkMemoryPropertyFlags properties,
    VkBuffer& buffer, VkDeviceMemory& memory)
{
    VkBufferCreateInfo bufferInfo = {};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = size;
    bufferInfo.usage = usage;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &bufferInfo, nullptr, &buffer) != VK_SUCCESS) return false;

    VkMemoryRequirements memReqs;
    vkGetBufferMemoryRequirements(device, buffer, &memReqs);

    VkMemoryAllocateInfo allocInfo = {};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = memReqs.size;
    allocInfo.memoryTypeIndex = FindMemoryType(physDevice, memReqs.memoryTypeBits, properties);
    if (allocInfo.memoryTypeIndex == UINT32_MAX) return false;

    if (vkAllocateMemory(device, &allocInfo, nullptr, &memory) != VK_SUCCESS) return false;
    vkBindBufferMemory(device, buffer, memory, 0);
    return true;
}

static bool CreateDepthImage(VkDevice device, VkPhysicalDevice physDevice,
    uint32_t width, uint32_t height,
    VkImage& image, VkDeviceMemory& memory)
{
    VkImageCreateInfo imageInfo = {};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = VK_FORMAT_D32_SFLOAT;
    imageInfo.extent = {width, height, 1};
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = 1;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
    if (vkCreateImage(device, &imageInfo, nullptr, &image) != VK_SUCCESS) return false;

    VkMemoryRequirements memReqs;
    vkGetImageMemoryRequirements(device, image, &memReqs);

    VkMemoryAllocateInfo allocInfo = {};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = memReqs.size;
    allocInfo.memoryTypeIndex = FindMemoryType(physDevice, memReqs.memoryTypeBits,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vkAllocateMemory(device, &allocInfo, nullptr, &memory) != VK_SUCCESS) return false;
    vkBindImageMemory(device, image, memory, 0);
    return true;
}

// Load a texture from disk, create VkImage + VkImageView, upload via staging buffer.
// If the file can't be loaded, creates a 1x1 fallback (white for basecolor/AO, flat blue for normal).
static bool CreateTextureFromFile(VkDevice device, VkPhysicalDevice physDevice,
    VkCommandPool cmdPool, VkQueue queue,
    const char* path, bool isNormalMap,
    VkImage& outImage, VkDeviceMemory& outMemory, VkImageView& outView)
{
    int w, h, channels;
    unsigned char* pixels = stbi_load(path, &w, &h, &channels, 4); // force RGBA
    bool fallback = false;
    if (!pixels) {
        LOG_WARN("Failed to load texture: %s — using fallback", path);
        w = h = 1;
        static unsigned char whitePixel[] = {255, 255, 255, 255};
        static unsigned char bluePixel[] = {128, 128, 255, 255}; // flat normal
        pixels = isNormalMap ? bluePixel : whitePixel;
        fallback = true;
    }

    VkDeviceSize imageSize = (VkDeviceSize)w * h * 4;

    // Full mip chain so the wood texture stays smooth under minification
    // (#396 W6 parity with GL/Win). Generated on the GPU via vkCmdBlitImage.
    uint32_t mipLevels = 1;
    for (int d = (w > h ? w : h); d > 1; d >>= 1) mipLevels++;

    // Staging buffer
    VkBuffer stagingBuffer;
    VkDeviceMemory stagingMemory;
    VkBufferCreateInfo bufInfo = {};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.size = imageSize;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    vkCreateBuffer(device, &bufInfo, nullptr, &stagingBuffer);

    VkMemoryRequirements memReqs;
    vkGetBufferMemoryRequirements(device, stagingBuffer, &memReqs);
    VkMemoryAllocateInfo allocInfo = {};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = memReqs.size;
    allocInfo.memoryTypeIndex = FindMemoryType(physDevice, memReqs.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    vkAllocateMemory(device, &allocInfo, nullptr, &stagingMemory);
    vkBindBufferMemory(device, stagingBuffer, stagingMemory, 0);

    void* data;
    vkMapMemory(device, stagingMemory, 0, imageSize, 0, &data);
    memcpy(data, pixels, (size_t)imageSize);
    vkUnmapMemory(device, stagingMemory);
    if (!fallback) stbi_image_free(pixels);

    // Create image
    VkImageCreateInfo imgInfo = {};
    imgInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imgInfo.imageType = VK_IMAGE_TYPE_2D;
    imgInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    imgInfo.extent = {(uint32_t)w, (uint32_t)h, 1};
    imgInfo.mipLevels = mipLevels;
    imgInfo.arrayLayers = 1;
    imgInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imgInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    // TRANSFER_SRC is required to read each level as the blit source when
    // downsampling into the next level.
    imgInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_SAMPLED_BIT;
    imgInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    vkCreateImage(device, &imgInfo, nullptr, &outImage);

    vkGetImageMemoryRequirements(device, outImage, &memReqs);
    allocInfo.allocationSize = memReqs.size;
    allocInfo.memoryTypeIndex = FindMemoryType(physDevice, memReqs.memoryTypeBits,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    vkAllocateMemory(device, &allocInfo, nullptr, &outMemory);
    vkBindImageMemory(device, outImage, outMemory, 0);

    // Copy staging → image via one-shot command buffer
    VkCommandBufferAllocateInfo cmdAlloc = {};
    cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdAlloc.commandPool = cmdPool;
    cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdAlloc.commandBufferCount = 1;
    VkCommandBuffer cmd;
    vkAllocateCommandBuffers(device, &cmdAlloc, &cmd);

    VkCommandBufferBeginInfo beginInfo = {};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &beginInfo);

    // Transition UNDEFINED → TRANSFER_DST
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = outImage;
    // All mip levels start UNDEFINED → transition the whole chain to TRANSFER_DST.
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 1};
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &barrier);

    VkBufferImageCopy region = {};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {(uint32_t)w, (uint32_t)h, 1};
    vkCmdCopyBufferToImage(cmd, stagingBuffer, outImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    // Generate the mip chain: blit each level down from the previous one with a
    // linear filter, transitioning each source level to SHADER_READ_ONLY once
    // it has been consumed. (mipLevels == 1 → the loop is skipped and only the
    // base level's final transition below runs.)
    barrier.subresourceRange.levelCount = 1;
    int32_t mipW = w, mipH = h;
    for (uint32_t i = 1; i < mipLevels; i++) {
        // level i-1: TRANSFER_DST → TRANSFER_SRC
        barrier.subresourceRange.baseMipLevel = i - 1;
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &barrier);

        VkImageBlit blit = {};
        blit.srcOffsets[0] = {0, 0, 0};
        blit.srcOffsets[1] = {mipW, mipH, 1};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 0, 1};
        blit.dstOffsets[0] = {0, 0, 0};
        blit.dstOffsets[1] = {mipW > 1 ? mipW / 2 : 1, mipH > 1 ? mipH / 2 : 1, 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, i, 0, 1};
        vkCmdBlitImage(cmd,
            outImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            outImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            1, &blit, VK_FILTER_LINEAR);

        // level i-1: TRANSFER_SRC → SHADER_READ_ONLY
        barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        barrier.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &barrier);

        if (mipW > 1) mipW /= 2;
        if (mipH > 1) mipH /= 2;
    }

    // Last level is still TRANSFER_DST → SHADER_READ_ONLY.
    barrier.subresourceRange.baseMipLevel = mipLevels - 1;
    barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &barrier);

    vkEndCommandBuffer(cmd);
    VkSubmitInfo submitInfo = {};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;
    vkQueueSubmit(queue, 1, &submitInfo, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);
    vkFreeCommandBuffers(device, cmdPool, 1, &cmd);

    // Cleanup staging
    vkDestroyBuffer(device, stagingBuffer, nullptr);
    vkFreeMemory(device, stagingMemory, nullptr);

    // Create image view
    VkImageViewCreateInfo viewInfo = {};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = outImage;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, mipLevels, 0, 1};
    vkCreateImageView(device, &viewInfo, nullptr, &outView);

    return !fallback;
}

// Store physDevice globally for depth image creation
static VkPhysicalDevice g_physDevice = VK_NULL_HANDLE;

static bool CreateSwapchainFramebuffers(VkRenderer& renderer,
    VkImage* images, uint32_t imageCount,
    uint32_t width, uint32_t height, VkFormat colorFormat)
{
    auto& fb = renderer.swapchainFBs;
    fb.width = width;
    fb.height = height;
    fb.colorViews.resize(imageCount);
    fb.depthViews.resize(imageCount);
    fb.framebuffers.resize(imageCount);

    // g_physDevice is set during GetVulkanPhysicalDevice
    VkPhysicalDevice physDevice = g_physDevice;

    if (!CreateDepthImage(renderer.device, physDevice, width, height,
        fb.depthImage, fb.depthMemory)) {
        return false;
    }

    for (uint32_t i = 0; i < imageCount; i++) {
        VkImageViewCreateInfo viewInfo = {};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = images[i];
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = colorFormat;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(renderer.device, &viewInfo, nullptr, &fb.colorViews[i]) != VK_SUCCESS)
            return false;

        VkImageViewCreateInfo depthViewInfo = {};
        depthViewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        depthViewInfo.image = fb.depthImage;
        depthViewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        depthViewInfo.format = VK_FORMAT_D32_SFLOAT;
        depthViewInfo.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(renderer.device, &depthViewInfo, nullptr, &fb.depthViews[i]) != VK_SUCCESS)
            return false;

        VkImageView attachments[] = {fb.colorViews[i], fb.depthViews[i]};
        VkFramebufferCreateInfo fbInfo = {};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = renderer.renderPass;
        fbInfo.attachmentCount = 2;
        fbInfo.pAttachments = attachments;
        fbInfo.width = width;
        fbInfo.height = height;
        fbInfo.layers = 1;
        if (vkCreateFramebuffer(renderer.device, &fbInfo, nullptr, &fb.framebuffers[i]) != VK_SUCCESS)
            return false;
    }
    return true;
}

static bool InitializeVkRenderer(VkRenderer& renderer, VkDevice device, VkPhysicalDevice physDevice,
    VkQueue graphicsQueue, uint32_t queueFamilyIndex, VkFormat colorFormat)
{
    renderer.device = device;
    renderer.graphicsQueue = graphicsQueue;
    g_physDevice = physDevice;

    // ADR-021 / INV-4.6: decide ONCE, here, whether the fragment shaders emit
    // scene-linear. This runs after CreateSwapchains() noted the colour format,
    // so dxr::RenderSceneLinear() is authoritative: `_SRGB` swapchain => the
    // attachment encodes on write => the shaders must hand it decoded (linear)
    // values, or the authored display-referred colour gets encoded twice and
    // washes out. DXR_TRUE_LINEAR overrides in both directions (see
    // color_policy.h). Same shape as the Windows VK cube apps (#1650).
    renderer.sceneLinear = dxr::RenderSceneLinear();
    const VkBool32 specLinearize = renderer.sceneLinear ? VK_TRUE : VK_FALSE;
    VkSpecializationMapEntry specEntry = {};
    specEntry.constantID = 0;  // layout(constant_id = 0) const bool uLinearize
    specEntry.offset = 0;
    specEntry.size = sizeof(VkBool32);
    VkSpecializationInfo fragSpec = {};
    fragSpec.mapEntryCount = 1;
    fragSpec.pMapEntries = &specEntry;
    fragSpec.dataSize = sizeof(specLinearize);
    fragSpec.pData = &specLinearize;

    // One-off init line (never per frame) so a washed-out capture can be told
    // apart from a mis-selected swapchain format without a rebuild.
    LOG_WARN("[color] colorFormat=%d sceneLinear=%s (%s)",
             (int)colorFormat,
             renderer.sceneLinear ? "yes" : "no",
             renderer.sceneLinear
                 ? "fragment shaders decode authored colour; the attachment re-encodes"
                 : "fragment shaders write authored display-referred bytes raw");

    // Render pass
    VkAttachmentDescription attachments[2] = {};
    attachments[0].format = colorFormat;
    attachments[0].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachments[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachments[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[0].finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    attachments[1].format = VK_FORMAT_D32_SFLOAT;
    attachments[1].samples = VK_SAMPLE_COUNT_1_BIT;
    attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachments[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachments[1].initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachments[1].finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;

    VkAttachmentReference colorRef = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkAttachmentReference depthRef = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};

    VkSubpassDescription subpass = {};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorRef;
    subpass.pDepthStencilAttachment = &depthRef;

    // One depth image is shared by every frame, and with several frames in
    // flight (VkFrameRing) the previous frame's pass may still be writing it:
    // order this pass's attachment writes after any earlier ones. The old
    // per-frame fence wait gave this ordering implicitly.
    VkSubpassDependency dep = {};
    dep.srcSubpass = VK_SUBPASS_EXTERNAL;
    dep.dstSubpass = 0;
    dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                       VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    dep.dstStageMask = dep.srcStageMask;
    dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rpInfo = {};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpInfo.attachmentCount = 2;
    rpInfo.pAttachments = attachments;
    rpInfo.subpassCount = 1;
    rpInfo.pSubpasses = &subpass;
    rpInfo.dependencyCount = 1;
    rpInfo.pDependencies = &dep;
    VK_CHECK(vkCreateRenderPass(device, &rpInfo, nullptr, &renderer.renderPass));

    // Create second render pass with LOAD instead of CLEAR (for second eye in SBS)
    attachments[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachments[0].initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    attachments[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachments[1].initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    VK_CHECK(vkCreateRenderPass(device, &rpInfo, nullptr, &renderer.renderPassLoad));

    // Grid pipeline layout (push constants only, 64 bytes)
    VkPushConstantRange gridPushRange = {};
    gridPushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    gridPushRange.offset = 0;
    gridPushRange.size = 64; // MVP matrix

    VkPipelineLayoutCreateInfo gridLayoutInfo = {};
    gridLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    gridLayoutInfo.pushConstantRangeCount = 1;
    gridLayoutInfo.pPushConstantRanges = &gridPushRange;
    VK_CHECK(vkCreatePipelineLayout(device, &gridLayoutInfo, nullptr, &renderer.pipelineLayout));

    // Descriptor set layout for textured cube (3 combined image samplers)
    VkDescriptorSetLayoutBinding bindings[3] = {};
    for (int i = 0; i < 3; i++) {
        bindings[i].binding = i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dslInfo = {};
    dslInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslInfo.bindingCount = 3;
    dslInfo.pBindings = bindings;
    VK_CHECK(vkCreateDescriptorSetLayout(device, &dslInfo, nullptr, &renderer.descriptorSetLayout));

    // Cube pipeline layout (descriptor set + 128 bytes push constants: MVP + model)
    VkPushConstantRange cubePushRange = {};
    cubePushRange.stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
    cubePushRange.offset = 0;
    cubePushRange.size = 128; // MVP + model matrices

    VkPipelineLayoutCreateInfo cubeLayoutInfo = {};
    cubeLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    cubeLayoutInfo.setLayoutCount = 1;
    cubeLayoutInfo.pSetLayouts = &renderer.descriptorSetLayout;
    cubeLayoutInfo.pushConstantRangeCount = 1;
    cubeLayoutInfo.pPushConstantRanges = &cubePushRange;
    VK_CHECK(vkCreatePipelineLayout(device, &cubeLayoutInfo, nullptr, &renderer.cubePipelineLayout));

    // Shader modules
    auto createShaderModule = [&](const uint32_t* code, size_t size) -> VkShaderModule {
        VkShaderModuleCreateInfo ci = {};
        ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        ci.codeSize = size;
        ci.pCode = code;
        VkShaderModule sm;
        vkCreateShaderModule(device, &ci, nullptr, &sm);
        return sm;
    };

    VkShaderModule cubeVert = createShaderModule(cubeTexturedVertSpv, sizeof(cubeTexturedVertSpv));
    VkShaderModule cubeFrag = createShaderModule(cubeTexturedFragSpv, sizeof(cubeTexturedFragSpv));
    VkShaderModule gridVert = createShaderModule(gridVertSpv, sizeof(gridVertSpv));
    VkShaderModule gridFrag = createShaderModule(gridFragSpv, sizeof(gridFragSpv));

    // Common pipeline states
    VkPipelineViewportStateCreateInfo viewportState = {};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1;
    viewportState.scissorCount = 1;

    VkPipelineRasterizationStateCreateInfo rasterizer = {};
    rasterizer.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rasterizer.polygonMode = VK_POLYGON_MODE_FILL;
    rasterizer.lineWidth = 1.0f;
    rasterizer.cullMode = VK_CULL_MODE_NONE;

    VkPipelineMultisampleStateCreateInfo multisampling = {};
    multisampling.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisampling.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo depthStencil = {};
    depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
    depthStencil.depthTestEnable = VK_TRUE;
    depthStencil.depthWriteEnable = VK_TRUE;
    depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;

    VkPipelineColorBlendAttachmentState colorBlendAttach = {};
    colorBlendAttach.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                      VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo colorBlend = {};
    colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    colorBlend.attachmentCount = 1;
    colorBlend.pAttachments = &colorBlendAttach;

    VkDynamicState dynamicStates[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dynamicState = {};
    dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamicState.dynamicStateCount = 2;
    dynamicState.pDynamicStates = dynamicStates;

    // Textured cube pipeline
    {
        VkPipelineShaderStageCreateInfo stages[2] = {};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = cubeVert;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = cubeFrag;
        stages[1].pName = "main";
        stages[1].pSpecializationInfo = &fragSpec;

        VkVertexInputBindingDescription binding = {};
        binding.stride = sizeof(CubeVertex);
        VkVertexInputAttributeDescription attrs[5] = {};
        attrs[0].location = 0; attrs[0].format = VK_FORMAT_R32G32B32_SFLOAT; attrs[0].offset = offsetof(CubeVertex, pos);
        attrs[1].location = 1; attrs[1].format = VK_FORMAT_R32G32B32A32_SFLOAT; attrs[1].offset = offsetof(CubeVertex, color);
        attrs[2].location = 2; attrs[2].format = VK_FORMAT_R32G32_SFLOAT; attrs[2].offset = offsetof(CubeVertex, uv);
        attrs[3].location = 3; attrs[3].format = VK_FORMAT_R32G32B32_SFLOAT; attrs[3].offset = offsetof(CubeVertex, normal);
        attrs[4].location = 4; attrs[4].format = VK_FORMAT_R32G32B32_SFLOAT; attrs[4].offset = offsetof(CubeVertex, tangent);

        VkPipelineVertexInputStateCreateInfo vertexInput = {};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &binding;
        vertexInput.vertexAttributeDescriptionCount = 5;
        vertexInput.pVertexAttributeDescriptions = attrs;

        VkPipelineInputAssemblyStateCreateInfo inputAssembly = {};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        VkGraphicsPipelineCreateInfo pipelineInfo = {};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        pipelineInfo.stageCount = 2;
        pipelineInfo.pStages = stages;
        pipelineInfo.pVertexInputState = &vertexInput;
        pipelineInfo.pInputAssemblyState = &inputAssembly;
        pipelineInfo.pViewportState = &viewportState;
        pipelineInfo.pRasterizationState = &rasterizer;
        pipelineInfo.pMultisampleState = &multisampling;
        pipelineInfo.pDepthStencilState = &depthStencil;
        pipelineInfo.pColorBlendState = &colorBlend;
        pipelineInfo.pDynamicState = &dynamicState;
        pipelineInfo.layout = renderer.cubePipelineLayout;
        pipelineInfo.renderPass = renderer.renderPass;
        VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &renderer.cubePipeline));
    }

    // Grid pipeline
    {
        VkPipelineShaderStageCreateInfo stages[2] = {};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = gridVert;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = gridFrag;
        stages[1].pName = "main";
        stages[1].pSpecializationInfo = &fragSpec;

        VkVertexInputBindingDescription binding = {};
        binding.stride = sizeof(GridVertex);
        VkVertexInputAttributeDescription attr = {};
        attr.format = VK_FORMAT_R32G32B32_SFLOAT;

        VkPipelineVertexInputStateCreateInfo vertexInput = {};
        vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
        vertexInput.vertexBindingDescriptionCount = 1;
        vertexInput.pVertexBindingDescriptions = &binding;
        vertexInput.vertexAttributeDescriptionCount = 1;
        vertexInput.pVertexAttributeDescriptions = &attr;

        VkPipelineInputAssemblyStateCreateInfo inputAssembly = {};
        inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
        inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_LINE_LIST;

        VkGraphicsPipelineCreateInfo pipelineInfo = {};
        pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        pipelineInfo.stageCount = 2;
        pipelineInfo.pStages = stages;
        pipelineInfo.pVertexInputState = &vertexInput;
        pipelineInfo.pInputAssemblyState = &inputAssembly;
        pipelineInfo.pViewportState = &viewportState;
        pipelineInfo.pRasterizationState = &rasterizer;
        pipelineInfo.pMultisampleState = &multisampling;
        pipelineInfo.pDepthStencilState = &depthStencil;
        pipelineInfo.pColorBlendState = &colorBlend;
        pipelineInfo.pDynamicState = &dynamicState;
        pipelineInfo.layout = renderer.pipelineLayout;
        pipelineInfo.renderPass = renderer.renderPass;
        VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &renderer.gridPipeline));

        // XR_DXR_cursor_depth sprite: same line list + grid FS, colour from the
        // push constant, drawn last with the depth test OFF (never occluded).
        VkShaderModule cursorVert = createShaderModule(cursorVertSpv, sizeof(cursorVertSpv));
        stages[0].module = cursorVert;
        VkPipelineDepthStencilStateCreateInfo noDepth = depthStencil;
        noDepth.depthTestEnable = VK_FALSE;
        noDepth.depthWriteEnable = VK_FALSE;
        pipelineInfo.pDepthStencilState = &noDepth;
        pipelineInfo.layout = renderer.cubePipelineLayout;
        VK_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &pipelineInfo, nullptr, &renderer.cursorPipeline));
        vkDestroyShaderModule(device, cursorVert, nullptr);
    }

    vkDestroyShaderModule(device, cubeVert, nullptr);
    vkDestroyShaderModule(device, cubeFrag, nullptr);
    vkDestroyShaderModule(device, gridVert, nullptr);
    vkDestroyShaderModule(device, gridFrag, nullptr);

    // Vertex/index buffers — textured cube with UV, normal, tangent per vertex
    //   pos[3], color[4], uv[2], normal[3], tangent[3] = 15 floats per vertex
    CubeVertex cubeVerts[] = {
        // Front face (-Z): normal (0,0,-1), tangent (1,0,0)
        {{-0.5f,-0.5f,-0.5f},{1,1,1,1},{0,1},{0,0,-1},{1,0,0}},
        {{-0.5f, 0.5f,-0.5f},{1,1,1,1},{0,0},{0,0,-1},{1,0,0}},
        {{ 0.5f, 0.5f,-0.5f},{1,1,1,1},{1,0},{0,0,-1},{1,0,0}},
        {{ 0.5f,-0.5f,-0.5f},{1,1,1,1},{1,1},{0,0,-1},{1,0,0}},
        // Back face (+Z): normal (0,0,1), tangent (-1,0,0)
        {{-0.5f,-0.5f, 0.5f},{1,1,1,1},{1,1},{0,0,1},{-1,0,0}},
        {{ 0.5f,-0.5f, 0.5f},{1,1,1,1},{0,1},{0,0,1},{-1,0,0}},
        {{ 0.5f, 0.5f, 0.5f},{1,1,1,1},{0,0},{0,0,1},{-1,0,0}},
        {{-0.5f, 0.5f, 0.5f},{1,1,1,1},{1,0},{0,0,1},{-1,0,0}},
        // Top face (+Y): normal (0,1,0), tangent (1,0,0)
        {{-0.5f, 0.5f,-0.5f},{1,1,1,1},{0,1},{0,1,0},{1,0,0}},
        {{-0.5f, 0.5f, 0.5f},{1,1,1,1},{0,0},{0,1,0},{1,0,0}},
        {{ 0.5f, 0.5f, 0.5f},{1,1,1,1},{1,0},{0,1,0},{1,0,0}},
        {{ 0.5f, 0.5f,-0.5f},{1,1,1,1},{1,1},{0,1,0},{1,0,0}},
        // Bottom face (-Y): normal (0,-1,0), tangent (1,0,0)
        {{-0.5f,-0.5f,-0.5f},{1,1,1,1},{0,0},{0,-1,0},{1,0,0}},
        {{ 0.5f,-0.5f,-0.5f},{1,1,1,1},{1,0},{0,-1,0},{1,0,0}},
        {{ 0.5f,-0.5f, 0.5f},{1,1,1,1},{1,1},{0,-1,0},{1,0,0}},
        {{-0.5f,-0.5f, 0.5f},{1,1,1,1},{0,1},{0,-1,0},{1,0,0}},
        // Left face (-X): normal (-1,0,0), tangent (0,0,-1)
        {{-0.5f,-0.5f, 0.5f},{1,1,1,1},{0,1},{-1,0,0},{0,0,-1}},
        {{-0.5f, 0.5f, 0.5f},{1,1,1,1},{0,0},{-1,0,0},{0,0,-1}},
        {{-0.5f, 0.5f,-0.5f},{1,1,1,1},{1,0},{-1,0,0},{0,0,-1}},
        {{-0.5f,-0.5f,-0.5f},{1,1,1,1},{1,1},{-1,0,0},{0,0,-1}},
        // Right face (+X): normal (1,0,0), tangent (0,0,1)
        {{ 0.5f,-0.5f,-0.5f},{1,1,1,1},{0,1},{1,0,0},{0,0,1}},
        {{ 0.5f, 0.5f,-0.5f},{1,1,1,1},{0,0},{1,0,0},{0,0,1}},
        {{ 0.5f, 0.5f, 0.5f},{1,1,1,1},{1,0},{1,0,0},{0,0,1}},
        {{ 0.5f,-0.5f, 0.5f},{1,1,1,1},{1,1},{1,0,0},{0,0,1}},
    };

    uint16_t cubeIndices[] = {
        0,1,2, 0,2,3, 4,5,6, 4,6,7, 8,9,10, 8,10,11,
        12,13,14, 12,14,15, 16,17,18, 16,18,19, 20,21,22, 20,22,23,
    };

    if (!CreateBuffer(device, physDevice, sizeof(cubeVerts),
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        renderer.cubeVertexBuffer, renderer.cubeVertexMemory)) return false;
    void* data;
    vkMapMemory(device, renderer.cubeVertexMemory, 0, sizeof(cubeVerts), 0, &data);
    memcpy(data, cubeVerts, sizeof(cubeVerts));
    vkUnmapMemory(device, renderer.cubeVertexMemory);

    if (!CreateBuffer(device, physDevice, sizeof(cubeIndices),
        VK_BUFFER_USAGE_INDEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        renderer.cubeIndexBuffer, renderer.cubeIndexMemory)) return false;
    vkMapMemory(device, renderer.cubeIndexMemory, 0, sizeof(cubeIndices), 0, &data);
    memcpy(data, cubeIndices, sizeof(cubeIndices));
    vkUnmapMemory(device, renderer.cubeIndexMemory);

    const int gridSize = 10;
    const float gridSpacing = 1.0f;
    std::vector<GridVertex> gridVerts;
    for (int i = -gridSize; i <= gridSize; i++) {
        gridVerts.push_back({{(float)i * gridSpacing, -1.0f, -gridSize * gridSpacing}});
        gridVerts.push_back({{(float)i * gridSpacing, -1.0f,  gridSize * gridSpacing}});
        gridVerts.push_back({{-gridSize * gridSpacing, -1.0f, (float)i * gridSpacing}});
        gridVerts.push_back({{ gridSize * gridSpacing, -1.0f, (float)i * gridSpacing}});
    }
    renderer.gridVertexCount = (int)gridVerts.size();

    VkDeviceSize gridBufSize = gridVerts.size() * sizeof(GridVertex);
    if (!CreateBuffer(device, physDevice, gridBufSize,
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        renderer.gridVertexBuffer, renderer.gridVertexMemory)) return false;
    vkMapMemory(device, renderer.gridVertexMemory, 0, gridBufSize, 0, &data);
    memcpy(data, gridVerts.data(), (size_t)gridBufSize);
    vkUnmapMemory(device, renderer.gridVertexMemory);

    // XR_DXR_cursor_depth sprite: crosshair + small square in its XY plane,
    // unit = the sprite height the runtime returns.
    static const GridVertex cursorLines[] = {
        {{-0.5f, 0.0f, 0.0f}}, {{-0.15f, 0.0f, 0.0f}}, {{0.15f, 0.0f, 0.0f}}, {{0.5f, 0.0f, 0.0f}},
        {{0.0f, -0.5f, 0.0f}}, {{0.0f, -0.15f, 0.0f}}, {{0.0f, 0.15f, 0.0f}}, {{0.0f, 0.5f, 0.0f}},
        {{-0.15f, -0.15f, 0.0f}}, {{0.15f, -0.15f, 0.0f}}, {{0.15f, -0.15f, 0.0f}}, {{0.15f, 0.15f, 0.0f}},
        {{0.15f, 0.15f, 0.0f}}, {{-0.15f, 0.15f, 0.0f}}, {{-0.15f, 0.15f, 0.0f}}, {{-0.15f, -0.15f, 0.0f}},
    };
    renderer.cursorVertexCount = (int)(sizeof(cursorLines) / sizeof(cursorLines[0]));
    if (!CreateBuffer(device, physDevice, sizeof(cursorLines),
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        renderer.cursorVertexBuffer, renderer.cursorVertexMemory)) return false;
    vkMapMemory(device, renderer.cursorVertexMemory, 0, sizeof(cursorLines), 0, &data);
    memcpy(data, cursorLines, sizeof(cursorLines));
    vkUnmapMemory(device, renderer.cursorVertexMemory);

    // Command pool + buffer
    VkCommandPoolCreateInfo poolInfo = {};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = queueFamilyIndex;
    VK_CHECK(vkCreateCommandPool(device, &poolInfo, nullptr, &renderer.commandPool));

    // Frame ring (default 3 in flight; DXR_VK_FRAMES_IN_FLIGHT overrides).
    // Grid / cube / cursor MVPs are push constants, so the ring owns no UBO.
    if (!renderer.ring.init(device, physDevice, graphicsQueue, queueFamilyIndex,
                            dxr::VkFrameRing::Config{})) {
        LOG_ERROR("VkFrameRing init failed");
        return false;
    }

    // Load textures and create descriptor set
    {
        std::string texDir = GetTextureDir();
        const char* texFiles[3] = {
            "Wood_Crate_001_basecolor.jpg",
            "Wood_Crate_001_normal.jpg",
            "Wood_Crate_001_ambientOcclusion.jpg",
        };
        bool isNormal[3] = {false, true, false};
        renderer.texturesLoaded = true;
        for (int i = 0; i < 3; i++) {
            std::string path = texDir + texFiles[i];
            if (!CreateTextureFromFile(device, physDevice, renderer.commandPool,
                    renderer.graphicsQueue, path.c_str(), isNormal[i],
                    renderer.texImages[i], renderer.texMemory[i], renderer.texViews[i])) {
                renderer.texturesLoaded = false;
            }
        }

        // Sampler (linear filtering, repeat wrap)
        VkSamplerCreateInfo samplerInfo = {};
        samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        samplerInfo.magFilter = VK_FILTER_LINEAR;
        samplerInfo.minFilter = VK_FILTER_LINEAR;
        samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
        samplerInfo.maxAnisotropy = 1.0f;
        // Trilinear: sample the full mip chain (built via vkCmdBlitImage in
        // CreateTextureFromFile) so the wood texture stays smooth under
        // minification (#396 W6 parity with GL/Win). VK_LOD_CLAMP_NONE uses
        // whatever mip levels the bound texture actually has.
        samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
        samplerInfo.minLod = 0.0f;
        samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
        VK_CHECK(vkCreateSampler(device, &samplerInfo, nullptr, &renderer.texSampler));

        // Descriptor pool and set
        VkDescriptorPoolSize poolSize = {};
        poolSize.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        poolSize.descriptorCount = 3;
        VkDescriptorPoolCreateInfo poolInfo = {};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = 1;
        poolInfo.poolSizeCount = 1;
        poolInfo.pPoolSizes = &poolSize;
        VK_CHECK(vkCreateDescriptorPool(device, &poolInfo, nullptr, &renderer.descriptorPool));

        VkDescriptorSetAllocateInfo dsAllocInfo = {};
        dsAllocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsAllocInfo.descriptorPool = renderer.descriptorPool;
        dsAllocInfo.descriptorSetCount = 1;
        dsAllocInfo.pSetLayouts = &renderer.descriptorSetLayout;
        VK_CHECK(vkAllocateDescriptorSets(device, &dsAllocInfo, &renderer.descriptorSet));

        // Update descriptor set with texture views
        VkDescriptorImageInfo imageInfos[3] = {};
        VkWriteDescriptorSet writes[3] = {};
        for (int i = 0; i < 3; i++) {
            imageInfos[i].sampler = renderer.texSampler;
            imageInfos[i].imageView = renderer.texViews[i];
            imageInfos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = renderer.descriptorSet;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[i].pImageInfo = &imageInfos[i];
        }
        vkUpdateDescriptorSets(device, 3, writes, 0, nullptr);

        if (renderer.texturesLoaded) {
            LOG_INFO("All crate textures loaded successfully");
        } else {
            LOG_WARN("Some textures missing — using fallback colors");
        }
    }

    LOG_INFO("Vulkan renderer initialized");
    return true;
}

struct EyeRenderParams {
    uint32_t viewportX, viewportY, width, height;
    float viewMat[16];
    float projMat[16];
};

// ============================================================================
// XR_DXR_cursor_depth (ADR-046) — same adoption as cube_handle_metal_macos.
//
// The app owns the depth: it answers "ray -> first cube hit" (RayHitCube) and
// displayxr-common's dxr::CursorDepth does the rest — the pointer as a canvas
// UV, the footprint rays from the outer eyes of the previous locate, the
// nearest hit, the struct chain on xrLocateViews, and hiding the OS cursor
// exactly while the depth cursor replaces it. Spec v5 (ADR-046 Amendment 2 B), the
// default: the runtime DRAWS it (XrCursorDepthDrawInfoDXR) - its default look,
// or our own sprite with DISPLAYXR_CURSOR_DEPTH_SPRITE=custom - and the app
// hides the OS cursor exactly while XrCursorDepthDrawStateDXR::willDraw.
// DISPLAYXR_CURSOR_DEPTH_DRAW=app: the app draws its crosshair last, depth
// test off, and hides the OS cursor while it does. Opt out with
// DISPLAYXR_CURSOR_DEPTH=0; DISPLAYXR_CURSOR_DEPTH_UV=u,v scripts the cursor
// for headless capture.
// ============================================================================

static const float kCubeSize = 0.06f;
static const float kCursorHeight = 0.04f; // fraction of canvas height

struct CursorDepthDraw {
    bool active = false;
    XrPosef pose = {{0, 0, 0, 1}, {0, 0, 0}};
    float height = 0.0f;
};
static CursorDepthDraw g_cursorDraw;

// Slab test against the cube as RenderScene places it: centred at
// (0, size/2, 0), edge `size`, rotated `rot` about +Y (mat4_rotation_y).
static bool RayHitCube(const XrVector3f &o, const XrVector3f &d, float rot, float &tOut)
{
    const float c = cosf(rot), s = sinf(rot), h = kCubeSize * 0.5f;
    // local = R^T (world - centre); R's columns are (c,0,-s), (0,1,0), (s,0,c).
    const float ox = o.x, oy = o.y - h, oz = o.z;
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

// Model matrix of the cursor sprite: pose (rotation then translation), scaled
// by the returned height. Column-major, like the other mat4_* helpers.
static void CursorSpriteModel(float *out)
{
    const XrQuaternionf q = g_cursorDraw.pose.orientation;
    float rot[16];
    mat4_identity(rot);
    rot[0] = 1 - 2 * (q.y * q.y + q.z * q.z);
    rot[1] = 2 * (q.x * q.y + q.z * q.w);
    rot[2] = 2 * (q.x * q.z - q.y * q.w);
    rot[4] = 2 * (q.x * q.y - q.z * q.w);
    rot[5] = 1 - 2 * (q.x * q.x + q.z * q.z);
    rot[6] = 2 * (q.y * q.z + q.x * q.w);
    rot[8] = 2 * (q.x * q.z + q.y * q.w);
    rot[9] = 2 * (q.y * q.z - q.x * q.w);
    rot[10] = 1 - 2 * (q.x * q.x + q.y * q.y);
    float trans[16], scl[16], tmp[16];
    mat4_translation(trans, g_cursorDraw.pose.position.x, g_cursorDraw.pose.position.y,
                     g_cursorDraw.pose.position.z);
    mat4_scale(scl, g_cursorDraw.height, g_cursorDraw.height, g_cursorDraw.height);
    mat4_multiply(tmp, rot, scl);
    mat4_multiply(out, trans, tmp);
}

// ============================================================================
// XR_DXR_cursor_depth v7 (ADR-046 Amendment 3) test content: a synthetic
// STEREO PHOTO (test_apps/common/stereo_photo_test.h) copied into each view's
// tile instead of the cube. DISPLAYXR_CURSOR_DEPTH_SOURCE=measured selects it
// (and the measured-disparity source); DISPLAYXR_STEREO_PHOTO=1 shows it alone;
// DISPLAYXR_STEREO_PHOTO_ANIMATE=1 pans it a pixel per frame (a playing video:
// every frame is a new measurement, nothing is answered from the cache).
// ============================================================================
struct VkStereoPhoto
{
    bool on = false;
    VkFormat format = VK_FORMAT_UNDEFINED;
    std::vector<VkImage> images; // the swapchain's
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    uint32_t w = 0, h = 0, pad = 32;
    int eyes = 0;
    bool animate = false;
    uint32_t frame = 0;
};
static VkStereoPhoto g_vkPhoto;

static bool EnsureVkStereoPhoto(VkDevice device, uint32_t w, uint32_t h, int eyes)
{
    VkStereoPhoto &sp = g_vkPhoto;
    if (sp.buf != VK_NULL_HANDLE && sp.w == w && sp.h == h && sp.eyes == eyes) return true;
    if (sp.buf != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device); // a size change only (setup, not per frame)
        vkDestroyBuffer(device, sp.buf, nullptr);
        vkFreeMemory(device, sp.mem, nullptr);
        sp.buf = VK_NULL_HANDLE;
    }
    const uint32_t tw = w + sp.pad; // a pan margin for the animated mode
    const VkDeviceSize view_bytes = (VkDeviceSize)tw * h * 4;
    if (!CreateBuffer(device, g_physDevice, view_bytes * eyes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, sp.buf, sp.mem)) {
        sp.buf = VK_NULL_HANDLE;
        return false;
    }
    uint8_t *mapped = nullptr;
    vkMapMemory(device, sp.mem, 0, VK_WHOLE_SIZE, 0, (void **)&mapped);
    const bool bgra = sp.format == VK_FORMAT_B8G8R8A8_UNORM || sp.format == VK_FORMAT_B8G8R8A8_SRGB;
    std::vector<uint8_t> px;
    for (int e = 0; e < eyes; e++) {
        dxr_test::PhotoFill(e, eyes, w, tw, h, bgra, px);
        memcpy(mapped + view_bytes * e, px.data(), px.size());
    }
    vkUnmapMemory(device, sp.mem);
    sp.w = w;
    sp.h = h;
    sp.eyes = eyes;
    LOG_INFO("stereo photo: %d views of %ux%u (%s; foreground +%.1f px crossed, ground %.1f px)", eyes, w, h,
             bgra ? "BGRA" : "RGBA", dxr_test::kPhotoForegroundD * w, dxr_test::kPhotoGroundD * w);
    return true;
}

// After the scene pass: copy each view's photo into its tile (image left in
// COLOR_ATTACHMENT_OPTIMAL, the render pass's final layout).
static void CopyVkStereoPhoto(VkRenderer &renderer, VkCommandBuffer cmd, uint32_t imageIndex,
                              const EyeRenderParams *eyes, int eyeCount)
{
    if (eyeCount < 1 || imageIndex >= g_vkPhoto.images.size()) return;
    if (!EnsureVkStereoPhoto(renderer.device, eyes[0].width, eyes[0].height, eyeCount)) return;
    VkImage img = g_vkPhoto.images[imageIndex];
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &b);
    const uint32_t tw = g_vkPhoto.w + g_vkPhoto.pad;
    const uint32_t scroll = g_vkPhoto.animate ? (g_vkPhoto.frame++ % g_vkPhoto.pad) : 0u;
    for (int e = 0; e < eyeCount; e++) {
        VkBufferImageCopy r = {};
        r.bufferOffset = (VkDeviceSize)tw * g_vkPhoto.h * 4 * e + (VkDeviceSize)scroll * 4;
        r.bufferRowLength = tw;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageOffset = {(int32_t)eyes[e].viewportX, (int32_t)eyes[e].viewportY, 0};
        r.imageExtent = {eyes[e].width < g_vkPhoto.w ? eyes[e].width : g_vkPhoto.w,
                         eyes[e].height < g_vkPhoto.h ? eyes[e].height : g_vkPhoto.h, 1};
        vkCmdCopyBufferToImage(cmd, g_vkPhoto.buf, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    }
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0,
                         nullptr, 0, nullptr, 1, &b);
}

static void RenderScene(VkRenderer& renderer, uint32_t imageIndex,
    const EyeRenderParams* eyes, int eyeCount)
{
    auto& fb = renderer.swapchainFBs;
    // INV-4.10: waits only the fence of the frame that used this ring slot N
    // frames ago (normally long signalled), then resets + begins its buffer.
    VkCommandBuffer cmd = renderer.ring.beginFrame();
    if (cmd == VK_NULL_HANDLE) return;

    // Transparent-background mode (DISPLAYXR_TRANSPARENT_BG=1) clears RGBA(0,0,0,0)
    // so the desktop shows through everywhere the cube isn't drawn. Pairs with
    // XrCocoaWindowBindingCreateInfoDXR.transparentBackgroundEnabled = XR_TRUE.
    static const bool transparent_bg = []() {
        const char *e = getenv("DISPLAYXR_TRANSPARENT_BG");
        return e != nullptr && *e != '\0' && *e != '0';
    }();
    VkClearValue clearValues[2] = {};
    clearValues[0].color = transparent_bg ? VkClearColorValue{{0.0f, 0.0f, 0.0f, 0.0f}}
                                          : VkClearColorValue{{0.05f, 0.05f, 0.1f, 1.0f}};
    // ADR-021 / INV-4.6: VkClearColorValue is taken in the attachment's OWN
    // space, so an `_SRGB` attachment encodes it -- the display-referred
    // background would come out visibly brighter than the cube drawn over it.
    // Decode it off the SAME latched flag the pipelines were specialized with.
    // Alpha (and so premultiplication) is linear in both spaces and is never
    // converted.
    if (renderer.sceneLinear) {
        for (int i = 0; i < 3; i++) {
            clearValues[0].color.float32[i] =
                dxr::DisplayReferredToSceneLinear(clearValues[0].color.float32[i]);
        }
    }
    clearValues[1].depthStencil = {1.0f, 0};

    VkRenderPassBeginInfo rpBegin = {};
    rpBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rpBegin.renderPass = renderer.renderPass;
    rpBegin.framebuffer = fb.framebuffers[imageIndex];
    rpBegin.renderArea = {{0, 0}, {fb.width, fb.height}};
    rpBegin.clearValueCount = 2;
    rpBegin.pClearValues = clearValues;
    vkCmdBeginRenderPass(cmd, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);

    // Render all eyes in a single render pass — just change viewport/scissor
    for (int eye = 0; eye < eyeCount; eye++) {
        const auto& e = eyes[eye];

        VkViewport viewport = {(float)e.viewportX, (float)(e.viewportY + e.height),
            (float)e.width, -(float)e.height, 0.0f, 1.0f};
        VkRect2D scissor = {{(int32_t)e.viewportX, (int32_t)e.viewportY}, {e.width, e.height}};
        vkCmdSetViewport(cmd, 0, 1, &viewport);
        vkCmdSetScissor(cmd, 0, 1, &scissor);

        float vp[16];
        mat4_multiply(vp, e.projMat, e.viewMat);

        // Draw grid
        {
            const float gridScale = 0.05f;
            float gridWorld[16], gridScl[16], gridTrans[16];
            mat4_scale(gridScl, gridScale, gridScale, gridScale);
            mat4_translation(gridTrans, 0, gridScale, 0);
            mat4_multiply(gridWorld, gridTrans, gridScl);
            float gridMvp[16];
            mat4_multiply(gridMvp, vp, gridWorld);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, renderer.gridPipeline);
            vkCmdPushConstants(cmd, renderer.pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, 64, gridMvp);
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &renderer.gridVertexBuffer, &offset);
            vkCmdDraw(cmd, renderer.gridVertexCount, 1, 0, 0);
        }

        // Draw cube (textured)
        {
            const float cubeSize = kCubeSize;
            const float cubeHeight = cubeSize / 2.0f;
            float rot[16], scl[16], trans[16], model[16], tmp[16];
            mat4_rotation_y(rot, renderer.cubeRotation);
            mat4_scale(scl, cubeSize, cubeSize, cubeSize);
            mat4_translation(trans, 0, cubeHeight, 0);
            mat4_multiply(tmp, scl, rot);
            mat4_multiply(model, trans, tmp);
            float mvp[16];
            mat4_multiply(mvp, vp, model);

            // Push constants: MVP (64 bytes) + model (64 bytes) = 128 bytes
            float pushData[32];
            memcpy(pushData, mvp, 64);
            memcpy(pushData + 16, model, 64);

            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, renderer.cubePipeline);
            vkCmdPushConstants(cmd, renderer.cubePipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, 128, pushData);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, renderer.cubePipelineLayout,
                0, 1, &renderer.descriptorSet, 0, nullptr);
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &renderer.cubeVertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, renderer.cubeIndexBuffer, 0, VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0);
        }

        // --- The pen (stylus mode) ---
        // Boxes with the textured cube; the pressure-coloured jack + ray by
        // re-drawing the cursor sprite's first segment with a matrix that maps
        // it onto each line (no extra pipeline).
        if (g_stylusMode) {
            VkDeviceSize offset = 0;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, renderer.cubePipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, renderer.cubePipelineLayout,
                0, 1, &renderer.descriptorSet, 0, nullptr);
            vkCmdBindVertexBuffers(cmd, 0, 1, &renderer.cubeVertexBuffer, &offset);
            vkCmdBindIndexBuffer(cmd, renderer.cubeIndexBuffer, 0, VK_INDEX_TYPE_UINT16);
            for (int i = 0; i < g_stylusDraws.boxCount; i++) {
                float pushData[32];
                mat4_multiply(pushData, vp, g_stylusDraws.boxes[i].model);
                memcpy(pushData + 16, g_stylusDraws.boxes[i].model, 64);
                vkCmdPushConstants(cmd, renderer.cubePipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, 128, pushData);
                vkCmdDrawIndexed(cmd, 36, 1, 0, 0, 0);
            }
            if (renderer.cursorPipeline != VK_NULL_HANDLE) {
                // The cursor sprite's first segment (cursorLines[0..1]).
                const float segA[3] = {-0.5f, 0.0f, 0.0f};
                const float segB[3] = {-0.15f, 0.0f, 0.0f};
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, renderer.cursorPipeline);
                vkCmdBindVertexBuffers(cmd, 0, 1, &renderer.cursorVertexBuffer, &offset);
                for (int i = 0; i < g_stylusDraws.lineCount; i++) {
                    const dxr::StylusLine &l = g_stylusDraws.lines[i];
                    float m[16];
                    dxr::StylusSegmentModel(segA, segB, l.p0, l.p1, m);
                    float pushData[20];
                    mat4_multiply(pushData, vp, m);
                    memcpy(pushData + 16, l.color, 16);
                    vkCmdPushConstants(cmd, renderer.cubePipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, 80, pushData);
                    vkCmdDraw(cmd, 2, 1, 0, 0);
                }
            }
        }

        // --- Depth-aware cursor (XR_DXR_cursor_depth): last, never occluded ---
        if (g_cursorDraw.active && renderer.cursorPipeline != VK_NULL_HANDLE) {
            float model[16];
            CursorSpriteModel(model);
            float pushData[20];
            mat4_multiply(pushData, vp, model);
            pushData[16] = 1.0f; // display-referred amber, as the Metal cube's
            pushData[17] = 0.85f;
            pushData[18] = 0.1f;
            pushData[19] = 1.0f;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, renderer.cursorPipeline);
            vkCmdPushConstants(cmd, renderer.cubePipelineLayout, VK_SHADER_STAGE_VERTEX_BIT, 0, 80, pushData);
            VkDeviceSize offset = 0;
            vkCmdBindVertexBuffers(cmd, 0, 1, &renderer.cursorVertexBuffer, &offset);
            vkCmdDraw(cmd, renderer.cursorVertexCount, 1, 0, 0);
        }
    }

    vkCmdEndRenderPass(cmd);

    // XR_DXR_cursor_depth v7 test content: the stereo photo over the cube.
    if (g_vkPhoto.on) {
        CopyVkStereoPhoto(renderer, cmd, imageIndex, eyes, eyeCount);
    }

    // ONE submit for every view, no wait. Must precede xrReleaseSwapchainImage
    // (the runtime composes on the same queue).
    VkResult r = renderer.ring.endFrame();
    if (r != VK_SUCCESS) LOG_WARN("VkFrameRing::endFrame: vkQueueSubmit failed (%d)", (int)r);
}

// Workspace chrome self-test (#48): one-shot clear of a chrome swapchain image
// to a solid RGBA color, leaving it in VK_IMAGE_LAYOUT_GENERAL — the layout the
// service's chrome composite expects shared cross-process images to rest in.
static void ClearVkImageToColor(VkDevice device, VkQueue queue, VkCommandPool pool,
    VkImage image, float r, float g, float b, float a) {
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(device, &ai, &cmd) != VK_SUCCESS) return;

    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);

    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkImageMemoryBarrier toDst = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toDst.srcAccessMask = 0;
    toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toDst.image = image;
    toDst.subresourceRange = range;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &toDst);

    VkClearColorValue color = {{r, g, b, a}};
    vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);

    VkImageMemoryBarrier toGeneral = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    toGeneral.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toGeneral.dstAccessMask = 0;
    toGeneral.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    toGeneral.image = image;
    toGeneral.subresourceRange = range;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
        0, 0, nullptr, 0, nullptr, 1, &toGeneral);

    vkEndCommandBuffer(cmd);
    VkSubmitInfo si = {VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    vkQueueWaitIdle(queue);
    vkFreeCommandBuffers(device, pool, 1, &cmd);
}

// Workspace self-test (#48 Phase 2): acquire image 0 of a controller swapchain,
// clear it to a solid color, release. Leaves it GENERAL (see ClearVkImageToColor).
static void FillWorkspaceSwapchain(XrSwapchain sc, VkDevice device, VkQueue queue, VkCommandPool pool,
    float r, float g, float b, float a) {
    uint32_t n = 0;
    xrEnumerateSwapchainImages(sc, 0, &n, nullptr);
    if (n == 0) return;
    std::vector<XrSwapchainImageVulkanKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    xrEnumerateSwapchainImages(sc, n, &n, (XrSwapchainImageBaseHeader*)imgs.data());
    uint32_t idx = 0;
    XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    if (!XR_SUCCEEDED(xrAcquireSwapchainImage(sc, &acq, &idx))) return;
    XrSwapchainImageWaitInfo wait = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(sc, &wait);
    ClearVkImageToColor(device, queue, pool, imgs[idx].image, r, g, b, a);
    XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(sc, &rel);
}

static void CleanupVkRenderer(VkRenderer& renderer) {
    if (renderer.device == VK_NULL_HANDLE) return;
    vkDeviceWaitIdle(renderer.device);
    if (g_vkPhoto.buf != VK_NULL_HANDLE) { // XR_DXR_cursor_depth v7 test content
        vkDestroyBuffer(renderer.device, g_vkPhoto.buf, nullptr);
        vkFreeMemory(renderer.device, g_vkPhoto.mem, nullptr);
        g_vkPhoto.buf = VK_NULL_HANDLE;
    }

    {
        auto& fb = renderer.swapchainFBs;
        for (auto f : fb.framebuffers) vkDestroyFramebuffer(renderer.device, f, nullptr);
        for (auto v : fb.colorViews) vkDestroyImageView(renderer.device, v, nullptr);
        for (auto v : fb.depthViews) vkDestroyImageView(renderer.device, v, nullptr);
        if (fb.depthImage) vkDestroyImage(renderer.device, fb.depthImage, nullptr);
        if (fb.depthMemory) vkFreeMemory(renderer.device, fb.depthMemory, nullptr);
    }

    renderer.ring.destroy(); // after vkDeviceWaitIdle above; frees its pool/fences
    if (renderer.commandPool) vkDestroyCommandPool(renderer.device, renderer.commandPool, nullptr);
    if (renderer.gridVertexBuffer) vkDestroyBuffer(renderer.device, renderer.gridVertexBuffer, nullptr);
    if (renderer.gridVertexMemory) vkFreeMemory(renderer.device, renderer.gridVertexMemory, nullptr);
    if (renderer.cubeIndexBuffer) vkDestroyBuffer(renderer.device, renderer.cubeIndexBuffer, nullptr);
    if (renderer.cubeIndexMemory) vkFreeMemory(renderer.device, renderer.cubeIndexMemory, nullptr);
    if (renderer.cubeVertexBuffer) vkDestroyBuffer(renderer.device, renderer.cubeVertexBuffer, nullptr);
    if (renderer.cubeVertexMemory) vkFreeMemory(renderer.device, renderer.cubeVertexMemory, nullptr);
    if (renderer.gridPipeline) vkDestroyPipeline(renderer.device, renderer.gridPipeline, nullptr);
    if (renderer.cursorPipeline) vkDestroyPipeline(renderer.device, renderer.cursorPipeline, nullptr);
    if (renderer.cursorVertexBuffer) vkDestroyBuffer(renderer.device, renderer.cursorVertexBuffer, nullptr);
    if (renderer.cursorVertexMemory) vkFreeMemory(renderer.device, renderer.cursorVertexMemory, nullptr);
    if (renderer.cubePipeline) vkDestroyPipeline(renderer.device, renderer.cubePipeline, nullptr);
    // Texture cleanup
    if (renderer.descriptorPool) vkDestroyDescriptorPool(renderer.device, renderer.descriptorPool, nullptr);
    if (renderer.descriptorSetLayout) vkDestroyDescriptorSetLayout(renderer.device, renderer.descriptorSetLayout, nullptr);
    if (renderer.texSampler) vkDestroySampler(renderer.device, renderer.texSampler, nullptr);
    for (int i = 0; i < 3; i++) {
        if (renderer.texViews[i]) vkDestroyImageView(renderer.device, renderer.texViews[i], nullptr);
        if (renderer.texImages[i]) vkDestroyImage(renderer.device, renderer.texImages[i], nullptr);
        if (renderer.texMemory[i]) vkFreeMemory(renderer.device, renderer.texMemory[i], nullptr);
    }
    if (renderer.cubePipelineLayout) vkDestroyPipelineLayout(renderer.device, renderer.cubePipelineLayout, nullptr);
    if (renderer.pipelineLayout) vkDestroyPipelineLayout(renderer.device, renderer.pipelineLayout, nullptr);
    if (renderer.renderPassLoad) vkDestroyRenderPass(renderer.device, renderer.renderPassLoad, nullptr);
    if (renderer.renderPass) vkDestroyRenderPass(renderer.device, renderer.renderPass, nullptr);
}

// HUD is composed by the runtime as an XR_EXT_window_space_layer; pixels are
// uploaded into the HUD swapchain image via a Vulkan staging buffer + copy
// (see UploadHudPixels below).

// ============================================================================
// macOS Window + Metal View
// ============================================================================

/*!
 * NSView subclass whose backing layer is a CAMetalLayer.
 * Same pattern as DisplayXRMetalView in comp_window_macos.m.
 */
@interface AppMetalView : NSView
@end

@implementation AppMetalView
- (CALayer *)makeBackingLayer {
    return [CAMetalLayer layer];
}
- (BOOL)wantsUpdateLayer {
    return YES;
}
// Camera mouse input lives on the view, not in the event pump: AppKit only
// hands a view the mouse-downs that land in it, after the window's title bar
// and resize band and after any local event monitor. So a click the runtime
// takes as a window move/resize (Metal's runtime-owned placement swallows
// the edge zone, ADR-050), or AppKit's own native resize, never reaches here
// and cannot rotate the cube. Reading LeftMouseDown/Dragged in the pump would
// see those clicks first. Drags arrive here only for a press this view took.
- (void)mouseDown:(NSEvent *)event {
    if ([event clickCount] >= 2) g_input.resetViewRequested = true;
}
- (void)mouseDragged:(NSEvent *)event {
    g_input.yaw   -= (float)[event deltaX] * 0.005f;
    g_input.pitch -= (float)[event deltaY] * 0.005f;
    if (g_input.pitch > 1.4f) g_input.pitch = 1.4f;
    if (g_input.pitch < -1.4f) g_input.pitch = -1.4f;
}
@end

// NSApplicationDelegate: prevent termination when the window is closed or app
// loses focus.  Without this, macOS terminates CLI-launched GUI apps as soon as
// the last window closes (applicationShouldTerminateAfterLastWindowClosed
// defaults to YES).
@interface AppDelegate : NSObject <NSApplicationDelegate>
@end
@implementation AppDelegate
- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    (void)sender;
    return NO;
}
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender {
    (void)sender;
    g_running = false;
    return NSTerminateCancel; // let our loop handle cleanup
}
@end

// NSWindowDelegate: translate window-close into g_running = false so the render
// loop exits gracefully; also keeps the app alive on focus loss.
@interface AppWindowDelegate : NSObject <NSWindowDelegate>
@end
@implementation AppWindowDelegate
- (BOOL)windowShouldClose:(NSWindow *)sender {
    (void)sender;
    g_running = false;
    return NO; // we handle teardown ourselves
}
@end

static AppDelegate *g_appDelegate = nil;
static AppWindowDelegate *g_windowDelegate = nil;

// Test knob: place the window's CONTENT rect at x,y,w,h in top-down global
// points (origin = the main display's top-left, the CGDisplayBounds /
// XrDisplayDesktopPositionDXR space), e.g. to put it on a given display or
// make it straddle two without dragging. Read from @p env_name; false when
// unset or malformed. Same knob as cube_handle_metal_macos.
static bool ApplyTestWindowRect(const char *env_name) {
    const char *e = getenv(env_name);
    if (e == nullptr || g_window == nil) {
        return false;
    }
    int x = 0, y = 0, w = 0, h = 0;
    if (sscanf(e, "%d,%d,%d,%d", &x, &y, &w, &h) != 4 || w <= 0 || h <= 0) {
        LOG_WARN("%s='%s' ignored (want x,y,w,h in top-down points)", env_name, e);
        return false;
    }
    NSScreen *primary = [NSScreen screens].firstObject;
    if (primary == nil) {
        return false;
    }
    const CGFloat bottom = primary.frame.size.height - (CGFloat)y - (CGFloat)h;
    NSRect content = NSMakeRect((CGFloat)x, bottom, (CGFloat)w, (CGFloat)h);
    NSRect frame = [g_window frameRectForContentRect:content];
    // setFrame:display: does not run constrainFrameRect, so a window may
    // straddle displays exactly where asked.
    [g_window setFrame:frame display:YES];
    LOG_INFO("%s: content rect -> %d,%d %dx%d pt (top-down)", env_name, x, y, w, h);
    return true;
}

static bool CreateMacOSWindow(uint32_t width, uint32_t height, int32_t screenLeft, int32_t screenTop) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        g_appDelegate = [[AppDelegate alloc] init];
        [NSApp setDelegate:g_appDelegate];

        // INV-1.3: open on the 3D panel (#715). (screenLeft, screenTop) is the
        // panel top-left in top-down global coordinates (origin = primary
        // top-left, XrDisplayDesktopPositionDXR); flip into AppKit's bottom-up
        // space. (0,0) = primary — the titled window is auto-constrained below
        // the menu bar, so it is always a safe create position.
        NSUInteger style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                           NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable;
        // Resolve the NSScreen that holds the panel's top-left, and put the
        // WHOLE window (title bar included) inside its visibleFrame. Placing
        // the content top AT the panel top pushes the title bar off-screen,
        // and AppKit then re-constrains the window onto [NSScreen mainScreen]
        // -- whichever screen has focus at launch, i.e. often the laptop.
        // Same fix as cube_handle_metal_macos.
        NSRect frame = NSMakeRect(100, 100, width, height);
        NSScreen *target = nil;
        NSScreen *primary = [NSScreen screens].firstObject;
        if (primary != nil) {
            const NSPoint p = NSMakePoint((CGFloat)screenLeft + 1.0,
                                          primary.frame.size.height - (CGFloat)screenTop - 1.0);
            for (NSScreen *s in [NSScreen screens]) {
                if (NSPointInRect(p, s.frame)) { target = s; break; }
            }
        }
        if (target != nil) {
            const NSRect vf = target.visibleFrame; // below that screen's menu bar
            const NSRect wf = [NSWindow frameRectForContentRect:NSMakeRect(0, 0, width, height) styleMask:style];
            const CGFloat titleH = wf.size.height - (CGFloat)height;
            frame = NSMakeRect(vf.origin.x, NSMaxY(vf) - titleH - (CGFloat)height, width, height);
        }

        g_window = [[NSWindow alloc] initWithContentRect:frame
                                               styleMask:style
                                                 backing:NSBackingStoreBuffered
                                                   defer:NO];
        if (target != nil) {
            // Global coordinates, title bar on-screen: no re-constrain.
            [g_window setFrame:[g_window frameRectForContentRect:frame] display:NO];
        }

        [g_window setTitle:@"Vulkan Cube — VK Native Compositor (External Window)"];
        [g_window setAcceptsMouseMovedEvents:YES];
        [g_window setReleasedWhenClosed:NO];

        g_windowDelegate = [[AppWindowDelegate alloc] init];
        [g_window setDelegate:g_windowDelegate];

        g_metalView = [[AppMetalView alloc] initWithFrame:frame];
        [g_metalView setWantsLayer:YES];

        // Set Retina scale so CAMetalLayer produces pixel-resolution drawables
        CAMetalLayer *metalLayer = (CAMetalLayer *)[g_metalView layer];
        if (metalLayer) {
            metalLayer.contentsScale = [g_window backingScaleFactor];
        }

        [g_window setContentView:g_metalView];

        // HUD now lives as an XR_EXT_window_space_layer composed by the runtime.

        (void)ApplyTestWindowRect("DXR_TEST_WINDOW_RECT");
        [g_window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];
        // Ordering front may re-constrain the frame onto one display; put
        // the test rect back once the window is on screen.
        (void)ApplyTestWindowRect("DXR_TEST_WINDOW_RECT");

        // Pump events so the window appears
        NSEvent *event;
        while ((event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                           untilDate:nil
                                              inMode:NSDefaultRunLoopMode
                                             dequeue:YES]) != nil) {
            [NSApp sendEvent:event];
        }
    }

    if (g_window == nil || g_metalView == nil) {
        LOG_ERROR("Failed to create macOS window");
        return false;
    }

    LOG_INFO("Created macOS window %ux%u with CAMetalLayer-backed NSView", width, height);
    return true;
}

// Apply a scroll-wheel tick to the view params. Shared by the in-process NSEvent
// path and the OOP forwarded-input path (#48). mods bits: 0=SHIFT, 1=CTRL, 2=ALT
// (the XR_DXR_spatial_workspace wire convention).
static void ApplyScrollFactor(float dy, uint32_t mods) {
    float factor = (dy > 0) ? 1.1f : (1.0f / 1.1f);
    bool shift = (mods & (1u << 0)) != 0;
    bool ctrl  = (mods & (1u << 1)) != 0;
    bool alt   = (mods & (1u << 2)) != 0;
    if (shift) {
        // Edit steadyIpdFactor (the ModeSwitch ramp target); seed ipdFactor in
        // lockstep for the idle/non-ramp render path.
        float v = g_input.viewParams.steadyIpdFactor * factor;
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        g_input.viewParams.steadyIpdFactor = v;
        g_input.viewParams.ipdFactor = v;
    } else if (ctrl) {
        g_input.viewParams.parallaxFactor *= factor;
        if (g_input.viewParams.parallaxFactor < 0.0f) g_input.viewParams.parallaxFactor = 0.0f;
        if (g_input.viewParams.parallaxFactor > 1.0f) g_input.viewParams.parallaxFactor = 1.0f;
    } else if (alt) {
        if (g_input.cameraMode) {
            // Reconverge at constant camera-rig gain f = m2v * invd * N (XR_DXR_view_rig
            // section 3): rescale m2v by old/new invd, so depth and head-motion parallax
            // do not fade as the convergence plane moves away (displayxr-unity#496).
            // Same rule as dxr::RigAdjustConvergence in displayxr-common >= the #105 fix.
            const float oldInvd = g_input.viewParams.invConvergenceDistance;
            g_input.viewParams.invConvergenceDistance *= factor;
            if (g_input.viewParams.invConvergenceDistance < 0.1f) g_input.viewParams.invConvergenceDistance = 0.1f;
            if (g_input.viewParams.invConvergenceDistance > 10.0f) g_input.viewParams.invConvergenceDistance = 10.0f;
            if (oldInvd > 0.0f) g_input.viewParams.cameraM2v *= oldInvd / g_input.viewParams.invConvergenceDistance;
        } else {
            g_input.viewParams.perspectiveFactor *= factor;
            if (g_input.viewParams.perspectiveFactor < 0.1f) g_input.viewParams.perspectiveFactor = 0.1f;
            if (g_input.viewParams.perspectiveFactor > 10.0f) g_input.viewParams.perspectiveFactor = 10.0f;
        }
    } else {
        if (g_input.cameraMode) {
            g_input.viewParams.zoomFactor *= factor;
            if (g_input.viewParams.zoomFactor < 0.1f) g_input.viewParams.zoomFactor = 0.1f;
            if (g_input.viewParams.zoomFactor > 10.0f) g_input.viewParams.zoomFactor = 10.0f;
        } else {
            g_input.viewParams.scaleFactor *= factor;
            if (g_input.viewParams.scaleFactor < 0.1f) g_input.viewParams.scaleFactor = 0.1f;
            if (g_input.viewParams.scaleFactor > 10.0f) g_input.viewParams.scaleFactor = 10.0f;
        }
    }
}

// Apply a printable-character key to g_input. Shared by the in-process NSEvent
// path and the OOP forwarded-input path (#48). Mirrors the per-character cases of
// the NSEvent KeyDown/KeyUp handlers (mode keys v/0-8, WASD/EQ camera, etc.).
static void ApplyCharKey(unichar ch, bool isDown, bool isRepeat) {
    if (isDown) {
        if (ch == 27) { g_running = false; }
        else if (ch == 'w') { g_input.keyW = true; }
        else if (ch == 'a') { g_input.keyA = true; }
        else if (ch == 's') { g_input.keyS = true; }
        else if (ch == 'd') { g_input.keyD = true; }
        else if (ch == 'e') { g_input.keyE = true; }
        else if (ch == 'q') { g_input.keyQ = true; }
        else if (ch == ' ') { g_input.resetViewRequested = true; }
        else if (ch == 'v' && !isRepeat) { g_input.cycleRenderingModeRequested = true; }
        else if (ch == 't' && !isRepeat) { g_input.eyeTrackingModeToggleRequested = true; }
        else if ((ch == 'i' || ch == 'I') && !isRepeat) { g_input.captureAtlasRequested = true; }
        else if (ch == 'c' && !isRepeat) { g_input.rigModeToggleRequested = true; }
        else if (ch >= '0' && ch <= '8' && !isRepeat) { g_input.absoluteRenderingModeRequested = (int32_t)(ch - '0'); }
    } else {
        if (ch == 'w') g_input.keyW = false;
        else if (ch == 'a') g_input.keyA = false;
        else if (ch == 's') g_input.keyS = false;
        else if (ch == 'd') g_input.keyD = false;
        else if (ch == 'e') g_input.keyE = false;
        else if (ch == 'q') g_input.keyQ = false;
    }
}

static void PumpMacOSEvents() {
    // Track whether left-click started in content area vs title bar.
    // Title bar drags should move the window, not rotate the scene.
    @autoreleasepool {
        NSEvent *event;
        while ((event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                           untilDate:nil
                                              inMode:NSDefaultRunLoopMode
                                             dequeue:YES]) != nil) {
            NSEventType type = [event type];

            // Left-button camera input: AppMetalView mouseDown:/mouseDragged:.
            if (type == NSEventTypeScrollWheel) {
                NSUInteger sm = [event modifierFlags];
                uint32_t mods = 0;
                if (sm & NSEventModifierFlagShift) mods |= 1u << 0;
                if (sm & NSEventModifierFlagControl) mods |= 1u << 1;
                if (sm & NSEventModifierFlagOption) mods |= 1u << 2;
                ApplyScrollFactor((float)[event scrollingDeltaY], mods);
            } else if (type == NSEventTypeKeyDown) {
                // Cmd+Ctrl+F fullscreen toggle (keyCode 3 = 'f', ignores character remapping)
                NSUInteger mods = [event modifierFlags];
                if ([event keyCode] == 3 &&
                    (mods & NSEventModifierFlagCommand) &&
                    (mods & NSEventModifierFlagControl) &&
                    ![event isARepeat]) {
                    ToggleBorderlessFullscreen();
                }
                else if ([[event characters] length] > 0) {
                    unichar ch = tolower([[event characters] characterAtIndex:0]);
                    bool isRepeat = [event isARepeat];
                    if ([event keyCode] == 48 /* kVK_Tab */ && !isRepeat &&
                        ([event modifierFlags] & NSEventModifierFlagShift)) {
                        // SHIFT+TAB so bare TAB stays free for the workspace shell's
                        // focus-cycle binding (matches the Windows test apps).
                        // NSEvent.characters returns 0x19 (NSBackTabCharacter) for
                        // SHIFT+TAB, not '\t' — gate on the hardware keyCode.
                        g_input.hudVisible = !g_input.hudVisible;
                    } else {
                        ApplyCharKey(ch, true, isRepeat);
                    }
                }
            } else if (type == NSEventTypeKeyUp) {
                if ([[event characters] length] > 0) {
                    unichar ch = tolower([[event characters] characterAtIndex:0]);
                    ApplyCharKey(ch, false, false);
                }
            }

            // Forward non-key events to NSApp; skip key events to prevent beep
            if (type != NSEventTypeKeyDown && type != NSEventTypeKeyUp) {
                [NSApp sendEvent:event];
            }
        }

        // Update window dimensions from actual drawable size (handles resize + fullscreen).
        // Multiply by backingScaleFactor to get pixel dimensions matching the Vulkan
        // surface extent (CAMetalLayer uses pixel dimensions on Retina).
        if (g_window != nil) {
            NSSize contentSize = [[g_window contentView] bounds].size;
            CGFloat backingScale = [g_window backingScaleFactor];
            g_windowW = (uint32_t)(contentSize.width * backingScale);
            g_windowH = (uint32_t)(contentSize.height * backingScale);
        }
    }
}

// ============================================================================
// Camera movement (ported from test_apps/common/input_handler.cpp)
// ============================================================================

static void UpdateCameraMovement(InputState& state, float deltaTime, float displayHeightM = 0.0f) {
    // Absolute SPACE reset — snap back to the initial DISPLAY-centric state via
    // the shared helper (display rig, pose origin/identity, initial vHeight,
    // every tunable default incl. cameraM2v=1).
    if (state.resetViewRequested) {
        state.resetViewRequested = false;
        float pos[3] = {state.cameraPosX, state.cameraPosY, state.cameraPosZ};
        dxr::RigResetToInitial(state.viewParams, state.cameraMode, pos, state.yaw, state.pitch,
                               state.initialVirtualDisplayHeight);
        state.cameraPosX = pos[0];
        state.cameraPosY = pos[1];
        state.cameraPosZ = pos[2];
        return;
    }

    // Disturbance-free rig round-trip toggle (C key) — delegate to the shared
    // converter so macOS and Windows apps behave identically. Pass the same
    // orientation quaternion the app submits to the runtime, plus the CANVAS
    // size the runtime renders into (NOT the full display).
    if (state.rigModeToggleRequested) {
        state.rigModeToggleRequested = false;
        XrQuaternionf rq;
        quat_from_yaw_pitch(state.yaw, state.pitch, &rq);
        const float quat[4] = {rq.x, rq.y, rq.z, rq.w};
        float pos[3] = {state.cameraPosX, state.cameraPosY, state.cameraPosZ};
        dxr::RigToggleMode(state.viewParams, state.cameraMode, pos, quat, state.canvasWidthM,
                           state.canvasHeightM, state.nominalViewerZ, displayHeightM);
        state.cameraPosX = pos[0];
        state.cameraPosY = pos[1];
        state.cameraPosZ = pos[2];
        return;
    }

    // Meters-to-virtual conversion (matches Kooima projection scaling)
    float m2v = 1.0f;
    if (state.viewParams.virtualDisplayHeight > 0.0f && displayHeightM > 0.0f)
        m2v = state.viewParams.virtualDisplayHeight / displayHeightM;

    const float moveSpeed = 0.1f * m2v / state.viewParams.scaleFactor;
    XrQuaternionf ori;
    quat_from_yaw_pitch(state.yaw, state.pitch, &ori);

    float fwdX, fwdY, fwdZ, rtX, rtY, rtZ, upX, upY, upZ;
    quat_rotate_vec3(ori, 0, 0, -1, &fwdX, &fwdY, &fwdZ);
    quat_rotate_vec3(ori, 1, 0, 0, &rtX, &rtY, &rtZ);
    quat_rotate_vec3(ori, 0, 1, 0, &upX, &upY, &upZ);

    float d = moveSpeed * deltaTime;
    if (state.keyW) { state.cameraPosX += fwdX*d; state.cameraPosY += fwdY*d; state.cameraPosZ += fwdZ*d; }
    if (state.keyS) { state.cameraPosX -= fwdX*d; state.cameraPosY -= fwdY*d; state.cameraPosZ -= fwdZ*d; }
    if (state.keyD) { state.cameraPosX += rtX*d; state.cameraPosY += rtY*d; state.cameraPosZ += rtZ*d; }
    if (state.keyA) { state.cameraPosX -= rtX*d; state.cameraPosY -= rtY*d; state.cameraPosZ -= rtZ*d; }
    if (state.keyE) { state.cameraPosX += upX*d; state.cameraPosY += upY*d; state.cameraPosZ += upZ*d; }
    if (state.keyQ) { state.cameraPosX -= upX*d; state.cameraPosY -= upY*d; state.cameraPosZ -= upZ*d; }
}

// ============================================================================
// OpenXR session management
// ============================================================================

struct SwapchainInfo {
    XrSwapchain swapchain = XR_NULL_HANDLE;
    int64_t format = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t imageCount = 0;
};

struct AppXrSession {
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId systemId = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace localSpace = XR_NULL_HANDLE;
    XrSpace viewSpace = XR_NULL_HANDLE;
    SwapchainInfo swapchain;

    uint32_t displayPixelWidth = 0;
    uint32_t displayPixelHeight = 0;

    XrViewConfigurationType viewConfigType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    std::vector<XrViewConfigurationView> configViews;

    XrSessionState sessionState = XR_SESSION_STATE_UNKNOWN;
    bool sessionRunning = false;
    bool exitRequested = false;
    bool hasCocoaWindowBinding = false;

    // XR_DXR_display_info
    bool hasDisplayInfoExt = false;
    float recommendedViewScaleX = 1.0f;
    float recommendedViewScaleY = 1.0f;
    // v16 XrDisplayDesktopPositionDXR — 3D panel top-left in virtual-desktop
    // pixels (top-down, origin = primary top-left); (0,0) = primary/unknown.
    int32_t displayScreenLeft = 0;
    int32_t displayScreenTop = 0;
    float displayWidthM = 0.0f;
    float displayHeightM = 0.0f;
    float nominalViewerX = 0.0f;
    float nominalViewerY = 0.0f;
    float nominalViewerZ = 0.5f;
    PFN_xrRequestDisplayModeDXR pfnRequestDisplayModeEXT = nullptr;
    PFN_xrRequestDisplayRenderingModeDXR pfnRequestDisplayRenderingModeEXT = nullptr;
    PFN_xrEnumerateDisplayRenderingModesDXR pfnEnumerateDisplayRenderingModesEXT = nullptr;

    // XR_DXR_atlas_capture (W6 of #396): runtime-owned 'I'-key atlas capture.
    bool hasAtlasCaptureExt = false;
    bool hasViewRigExt = false;  // XR_DXR_view_rig (#396 W7)
    bool hasCursorDepthExt = false; // XR_DXR_cursor_depth (ADR-046)
    uint32_t cursorDepthSpecVersion = 0;
    // XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B):
    // DISPLAYXR_CURSOR_DEPTH_DRAW=runtime (default) | app. Runtime: chain
    // XrCursorDepthDrawInfoDXR and let the runtime draw the cursor; hide the
    // OS cursor exactly while XrCursorDepthDrawStateDXR::willDraw. App: draw
    // the crosshair ourselves from the placement (v1-v4 behaviour).
    bool cursorDepthRuntimeDraw = false;
    // DISPLAYXR_CURSOR_DEPTH_SPRITE=custom: hand the runtime our own sprite
    // (a cyan ring with a dot) instead of its default look.
    bool cursorDepthCustomSprite = false;
    XrSwapchain cursorSpriteSwapchain = XR_NULL_HANDLE;
    PFN_xrCaptureAtlasDXR pfnCaptureAtlasEXT = nullptr;

    // XR_DXR_spatial_workspace (#48): when running OOP via the service, the
    // service window owns keyboard/mouse focus, so the app polls forwarded input
    // events here instead of its own (unfocused) NSWindow.
    bool hasSpatialWorkspaceExt = false;
    PFN_xrEnumerateWorkspaceInputEventsDXR pfnEnumerateWorkspaceInputEventsEXT = nullptr;
    // Enumerated rendering mode info. currentModeIndex is initialized to mode 1
    // as a fallback for runtimes that don't expose isActive; v13+ runtimes
    // replace it via the enumerate step (initial-mode-sync, #234/#239).
    uint32_t currentModeIndex = 1;
    uint32_t renderingModeCount = 0;
    char renderingModeNames[8][XR_MAX_SYSTEM_NAME_SIZE] = {};
    uint32_t renderingModeViewCounts[8] = {};
    uint32_t renderingModeTileColumns[8] = {};
    uint32_t renderingModeTileRows[8] = {};
    float renderingModeScaleX[8] = {};
    float renderingModeScaleY[8] = {};
    bool renderingModeDisplay3D[8] = {};
    bool renderingModeIsRequestable[8] = {};  // v13: false when workspace-locked

    // Eye tracking mode control (XR_DXR_display_info v6)
    uint32_t supportedEyeTrackingModes = 0;
    uint32_t defaultEyeTrackingMode = 0;
    bool isEyeTracking = false;
    uint32_t activeEyeTrackingMode = 0;
    PFN_xrRequestEyeTrackingModeDXR pfnRequestEyeTrackingModeEXT = nullptr;

    // Eye tracking data for HUD
    uint32_t eyeCount = 2;
    float eyePositions[8][3] = {};  // [view][x,y,z] — raw per-eye positions in display space
    bool eyeTrackingActive = false;

    // System name from xrGetSystemProperties
    char systemName[XR_MAX_SYSTEM_NAME_SIZE] = {};
};

static bool InitializeOpenXR(AppXrSession& xr) {
    LOG_INFO("Initializing OpenXR...");

    uint32_t extensionCount = 0;
    XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, 0, &extensionCount, nullptr));

    std::vector<XrExtensionProperties> extensions(extensionCount, {XR_TYPE_EXTENSION_PROPERTIES});
    XR_CHECK(xrEnumerateInstanceExtensionProperties(nullptr, extensionCount, &extensionCount, extensions.data()));

    bool hasVulkan = false;
    bool hasLift = false;
    for (const auto& ext : extensions) {
        if (strcmp(ext.extensionName, XR_KHR_VULKAN_ENABLE_EXTENSION_NAME) == 0) hasVulkan = true;
        if (strcmp(ext.extensionName, XR_DXR_LIFT_EXTENSION_NAME) == 0) hasLift = true;
        if (strcmp(ext.extensionName, XR_DXR_COCOA_WINDOW_BINDING_EXTENSION_NAME) == 0) {
            xr.hasCocoaWindowBinding = true;
        }
        if (strcmp(ext.extensionName, XR_DXR_DISPLAY_INFO_EXTENSION_NAME) == 0) {
            xr.hasDisplayInfoExt = true;
        }
        if (strcmp(ext.extensionName, XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME) == 0) {
            xr.hasAtlasCaptureExt = true;
        }
        if (strcmp(ext.extensionName, XR_DXR_VIEW_RIG_EXTENSION_NAME) == 0) {
            xr.hasViewRigExt = true;
        }
        if (g_stylusMode && strcmp(ext.extensionName, XR_LOGITECH_MX_INK_STYLUS_INTERACTION_EXTENSION_NAME) == 0) {
            g_hasMxInkExt = true;
        }
        if (strcmp(ext.extensionName, XR_DXR_CURSOR_DEPTH_EXTENSION_NAME) == 0) {
            xr.hasCursorDepthExt = true;
            xr.cursorDepthSpecVersion = ext.extensionVersion;
        }
        if (strcmp(ext.extensionName, XR_DXR_SPATIAL_WORKSPACE_EXTENSION_NAME) == 0) {
            xr.hasSpatialWorkspaceExt = true;
        }
    }

    if (!hasVulkan) {
        LOG_ERROR("XR_KHR_vulkan_enable not supported");
        return false;
    }

    LOG_INFO("XR_DXR_cocoa_window_binding: %s", xr.hasCocoaWindowBinding ? "available" : "not available");
    LOG_INFO("XR_DXR_display_info: %s", xr.hasDisplayInfoExt ? "available" : "not available");
    LOG_INFO("XR_DXR_atlas_capture: %s", xr.hasAtlasCaptureExt ? "available" : "not available");
    LOG_INFO("XR_DXR_view_rig: %s", xr.hasViewRigExt ? "AVAILABLE" : "NOT FOUND");

    // Build extension list
    std::vector<const char*> enabledExtensions;
    enabledExtensions.push_back(XR_KHR_VULKAN_ENABLE_EXTENSION_NAME);
    if (xr.hasCocoaWindowBinding) {
        enabledExtensions.push_back(XR_DXR_COCOA_WINDOW_BINDING_EXTENSION_NAME);
    }
    if (xr.hasDisplayInfoExt) {
        enabledExtensions.push_back(XR_DXR_DISPLAY_INFO_EXTENSION_NAME);
    }
    if (xr.hasAtlasCaptureExt) {
        enabledExtensions.push_back(XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME);
    }
    if (xr.hasViewRigExt) {
        enabledExtensions.push_back(XR_DXR_VIEW_RIG_EXTENSION_NAME);
    }
    if (g_hasMxInkExt) {
        enabledExtensions.push_back(XR_LOGITECH_MX_INK_STYLUS_INTERACTION_EXTENSION_NAME);
    }
    if (g_stylusMode) {
        LOG_INFO("XR_LOGITECH_mx_ink_stylus_interaction: %s", g_hasMxInkExt ? "ENABLED" : "NOT FOUND");
    }
    if (xr.hasCursorDepthExt) {
        const char *opt = getenv("DISPLAYXR_CURSOR_DEPTH");
        if (opt != nullptr && strcmp(opt, "0") == 0) {
            xr.hasCursorDepthExt = false; // opted out: the runtime does no cursor work
        } else {
            enabledExtensions.push_back(XR_DXR_CURSOR_DEPTH_EXTENSION_NAME);
        }
    }
    LOG_INFO("XR_DXR_cursor_depth: %s", xr.hasCursorDepthExt ? "ENABLED" : "off");
    if (xr.hasCursorDepthExt) {
        // Spec v5: who draws the cursor. Default: the runtime.
        const char *drawWho = getenv("DISPLAYXR_CURSOR_DEPTH_DRAW");
        const bool wantApp = drawWho != nullptr && strcmp(drawWho, "app") == 0;
        if (!wantApp && xr.cursorDepthSpecVersion >= 5) {
            xr.cursorDepthRuntimeDraw = true;
            const char *sprite = getenv("DISPLAYXR_CURSOR_DEPTH_SPRITE");
            xr.cursorDepthCustomSprite = sprite != nullptr && strcmp(sprite, "custom") == 0;
        } else if (!wantApp) {
            LOG_WARN("XR_DXR_cursor_depth v%u has no runtime-drawn cursor (needs v5) - drawing it ourselves",
                     xr.cursorDepthSpecVersion);
        }
        LOG_INFO("XR_DXR_cursor_depth draw: %s",
                 !xr.cursorDepthRuntimeDraw ? "APP (crosshair from the placement)"
                 : xr.cursorDepthCustomSprite ? "RUNTIME, custom sprite (cyan ring)"
                                              : "RUNTIME, default look");
    }
    if (xr.hasSpatialWorkspaceExt && g_liftProbe.enabled &&
        getenv("XRT_FORCE_MODE") == nullptr) {
        // A hybrid runtime routes any session that enables the workspace
        // extension through the service (IPC); --lift is here to exercise the
        // IN-PROCESS lift link, so it leaves it off (XRT_FORCE_MODE=ipc still
        // gives the IPC route on purpose).
        LOG_INFO("--lift: XR_DXR_spatial_workspace left off so the session "
                 "stays in-process");
        xr.hasSpatialWorkspaceExt = false;
    }
    if (xr.hasSpatialWorkspaceExt) {
        enabledExtensions.push_back(XR_DXR_SPATIAL_WORKSPACE_EXTENSION_NAME);
    }
    LOG_INFO("XR_DXR_spatial_workspace: %s", xr.hasSpatialWorkspaceExt ? "available" : "not available");
    if (g_liftProbe.enabled) {
        if (hasLift) {
            enabledExtensions.push_back(XR_DXR_LIFT_EXTENSION_NAME);
        } else {
            LOG_WARN("--lift: XR_DXR_lift not advertised by the runtime; probe off");
            g_liftProbe.enabled = false;
        }
    }

    XrInstanceCreateInfo createInfo = {XR_TYPE_INSTANCE_CREATE_INFO};
    strncpy(createInfo.applicationInfo.applicationName, "SimCubeExtMacOS", XR_MAX_APPLICATION_NAME_SIZE);
    createInfo.applicationInfo.applicationVersion = 1;
    createInfo.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    createInfo.enabledExtensionCount = (uint32_t)enabledExtensions.size();
    createInfo.enabledExtensionNames = enabledExtensions.data();

    XR_CHECK(xrCreateInstance(&createInfo, &xr.instance));
    LOG_INFO("OpenXR instance created");
    g_liftProbe.OnInstance(xr.instance);

    XrSystemGetInfo sysInfo = {XR_TYPE_SYSTEM_GET_INFO};
    sysInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XR_CHECK(xrGetSystem(xr.instance, &sysInfo, &xr.systemId));
    LOG_INFO("Got system ID: %llu", (unsigned long long)xr.systemId);

    // Get system name
    {
        XrSystemProperties sysProps = {XR_TYPE_SYSTEM_PROPERTIES};
        if (XR_SUCCEEDED(xrGetSystemProperties(xr.instance, xr.systemId, &sysProps))) {
            memcpy(xr.systemName, sysProps.systemName, sizeof(xr.systemName));
            LOG_INFO("System name: %s", xr.systemName);
        }
    }

    // Query display info via XR_DXR_display_info
    if (xr.hasDisplayInfoExt) {
        XrSystemProperties sysProps = {XR_TYPE_SYSTEM_PROPERTIES};
        XrDisplayInfoDXR displayInfo = {};
        displayInfo.type = XR_TYPE_DISPLAY_INFO_DXR;
        XrEyeTrackingModeCapabilitiesDXR eyeCaps = {};
        eyeCaps.type = (XrStructureType)XR_TYPE_EYE_TRACKING_MODE_CAPABILITIES_DXR;
        // INV-1.3: panel desktop position, so the window opens on the 3D panel
        // instead of the primary monitor (spec v16, #715). Chained at the tail.
        XrDisplayDesktopPositionDXR desktopPos = {};
        desktopPos.type = XR_TYPE_DISPLAY_DESKTOP_POSITION_DXR;
        displayInfo.next = &eyeCaps;
        eyeCaps.next = &desktopPos;
        sysProps.next = &displayInfo;
        if (XR_SUCCEEDED(xrGetSystemProperties(xr.instance, xr.systemId, &sysProps))) {
            xr.recommendedViewScaleX = displayInfo.recommendedViewScaleX;
            xr.recommendedViewScaleY = displayInfo.recommendedViewScaleY;
            xr.displayWidthM = displayInfo.displaySizeMeters.width;
            xr.displayHeightM = displayInfo.displaySizeMeters.height;
            xr.nominalViewerX = displayInfo.nominalViewerPositionInDisplaySpace.x;
            xr.nominalViewerY = displayInfo.nominalViewerPositionInDisplaySpace.y;
            xr.nominalViewerZ = displayInfo.nominalViewerPositionInDisplaySpace.z;
            xr.displayPixelWidth = displayInfo.displayPixelWidth;
            xr.displayPixelHeight = displayInfo.displayPixelHeight;
            xr.supportedEyeTrackingModes = (uint32_t)eyeCaps.supportedModes;
            xr.defaultEyeTrackingMode = (uint32_t)eyeCaps.defaultMode;
            xr.displayScreenLeft = desktopPos.left;
            xr.displayScreenTop = desktopPos.top;
            LOG_INFO("Display desktop position: (%d, %d)", xr.displayScreenLeft, xr.displayScreenTop);
            LOG_INFO("Display pixels: %ux%u", xr.displayPixelWidth, xr.displayPixelHeight);
            LOG_INFO("Display info: %.3fx%.3f m, scale=%.2fx%.2f, nominal=(%.3f,%.3f,%.3f)",
                xr.displayWidthM, xr.displayHeightM,
                xr.recommendedViewScaleX, xr.recommendedViewScaleY,
                xr.nominalViewerX, xr.nominalViewerY, xr.nominalViewerZ);
            LOG_INFO("Eye tracking: supported=0x%x, default=%u",
                xr.supportedEyeTrackingModes, xr.defaultEyeTrackingMode);
        }

        // Load display extension function pointers
        xrGetInstanceProcAddr(xr.instance, "xrRequestDisplayModeDXR",
            (PFN_xrVoidFunction*)&xr.pfnRequestDisplayModeEXT);
        xrGetInstanceProcAddr(xr.instance, "xrRequestDisplayRenderingModeDXR",
            (PFN_xrVoidFunction*)&xr.pfnRequestDisplayRenderingModeEXT);
        xrGetInstanceProcAddr(xr.instance, "xrEnumerateDisplayRenderingModesDXR",
            (PFN_xrVoidFunction*)&xr.pfnEnumerateDisplayRenderingModesEXT);

        // XR_DXR_atlas_capture (W6 of #396): resolve the runtime-owned capture entry.
        if (xr.hasAtlasCaptureExt) {
            xrGetInstanceProcAddr(xr.instance, "xrCaptureAtlasDXR",
                (PFN_xrVoidFunction*)&xr.pfnCaptureAtlasEXT);
            LOG_INFO("xrCaptureAtlasDXR: %s", xr.pfnCaptureAtlasEXT ? "resolved" : "NULL");
        }

        // XR_DXR_spatial_workspace (#48): forwarded keyboard/mouse for the OOP route.
        if (xr.hasSpatialWorkspaceExt) {
            xrGetInstanceProcAddr(xr.instance, "xrEnumerateWorkspaceInputEventsDXR",
                (PFN_xrVoidFunction*)&xr.pfnEnumerateWorkspaceInputEventsEXT);
            LOG_INFO("xrEnumerateWorkspaceInputEventsDXR: %s",
                xr.pfnEnumerateWorkspaceInputEventsEXT ? "resolved" : "NULL");
        }

        // Load eye tracking mode request function pointer
        if (xr.supportedEyeTrackingModes != 0) {
            xrGetInstanceProcAddr(xr.instance, "xrRequestEyeTrackingModeDXR",
                (PFN_xrVoidFunction*)&xr.pfnRequestEyeTrackingModeEXT);
        }
    }

    // #1486: this app derives its per-frame view count from the ACTIVE DXR
    // rendering mode, so it must run on the view configuration that reports the
    // device MAX (4 on sim_display Quad). PRIMARY_STEREO now reports exactly 2
    // and xrEndFrame rejects viewCount > 2 under it. Falls back to
    // PRIMARY_STEREO on a runtime that doesn't enumerate the DXR type.
    xr.viewConfigType = DxrSelectViewConfigType(xr.instance, xr.systemId);
    LOG_INFO("View configuration type: %s", DxrViewConfigTypeName(xr.viewConfigType));

    uint32_t viewCount = 0;
    XR_CHECK(xrEnumerateViewConfigurationViews(xr.instance, xr.systemId, xr.viewConfigType, 0, &viewCount, nullptr));
    xr.configViews.resize(viewCount, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    XR_CHECK(xrEnumerateViewConfigurationViews(xr.instance, xr.systemId, xr.viewConfigType,
        viewCount, &viewCount, xr.configViews.data()));

    for (uint32_t i = 0; i < viewCount; i++) {
        LOG_INFO("  View %u: %ux%u", i,
            xr.configViews[i].recommendedImageRectWidth,
            xr.configViews[i].recommendedImageRectHeight);
    }

    return true;
}

static bool GetVulkanGraphicsRequirements(AppXrSession& xr) {
    PFN_xrGetVulkanGraphicsRequirementsKHR pfn = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(xr.instance, "xrGetVulkanGraphicsRequirementsKHR",
        (PFN_xrVoidFunction*)&pfn));

    XrGraphicsRequirementsVulkanKHR graphicsReq = {XR_TYPE_GRAPHICS_REQUIREMENTS_VULKAN_KHR};
    XR_CHECK(pfn(xr.instance, xr.systemId, &graphicsReq));
    return true;
}

static bool CreateVulkanInstance(AppXrSession& xr, VkInstance& vkInstance) {
    PFN_xrGetVulkanInstanceExtensionsKHR pfn = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(xr.instance, "xrGetVulkanInstanceExtensionsKHR",
        (PFN_xrVoidFunction*)&pfn));

    uint32_t bufferSize = 0;
    pfn(xr.instance, xr.systemId, 0, &bufferSize, nullptr);
    std::string extensionsStr(bufferSize, '\0');
    pfn(xr.instance, xr.systemId, bufferSize, &bufferSize, extensionsStr.data());

    std::vector<std::string> extensionStorage;
    std::vector<const char*> extensionPtrs;
    size_t start = 0;
    for (size_t i = 0; i <= extensionsStr.size(); i++) {
        if (i == extensionsStr.size() || extensionsStr[i] == ' ' || extensionsStr[i] == '\0') {
            if (i > start) {
                extensionStorage.push_back(extensionsStr.substr(start, i - start));
                extensionPtrs.push_back(extensionStorage.back().c_str());
            }
            start = i + 1;
        }
    }

    // Check for portability enumeration
    uint32_t availCount = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &availCount, nullptr);
    std::vector<VkExtensionProperties> availExts(availCount);
    vkEnumerateInstanceExtensionProperties(nullptr, &availCount, availExts.data());

    bool hasPortabilityEnum = false;
    for (const auto& e : availExts) {
        if (strcmp(e.extensionName, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME) == 0) {
            hasPortabilityEnum = true;
            extensionPtrs.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
            break;
        }
    }

    VkApplicationInfo appInfo = {};
    appInfo.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    appInfo.pApplicationName = "SimCubeExtMacOS";
    appInfo.apiVersion = VK_API_VERSION_1_0;

    VkInstanceCreateInfo createInfo = {};
    createInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    createInfo.pApplicationInfo = &appInfo;
    createInfo.enabledExtensionCount = (uint32_t)extensionPtrs.size();
    createInfo.ppEnabledExtensionNames = extensionPtrs.data();
    if (hasPortabilityEnum) {
        createInfo.flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }

    VK_CHECK(vkCreateInstance(&createInfo, nullptr, &vkInstance));
    LOG_INFO("Vulkan instance created");
    return true;
}

static bool GetVulkanPhysicalDevice(AppXrSession& xr, VkInstance vkInstance, VkPhysicalDevice& physDevice) {
    PFN_xrGetVulkanGraphicsDeviceKHR pfn = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(xr.instance, "xrGetVulkanGraphicsDeviceKHR",
        (PFN_xrVoidFunction*)&pfn));
    XR_CHECK(pfn(xr.instance, xr.systemId, vkInstance, &physDevice));
    g_physDevice = physDevice;

    VkPhysicalDeviceProperties props;
    vkGetPhysicalDeviceProperties(physDevice, &props);
    LOG_INFO("Vulkan physical device: %s", props.deviceName);
    return true;
}

static bool FindGraphicsQueueFamily(VkPhysicalDevice physDevice, uint32_t& queueFamilyIndex) {
    uint32_t count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physDevice, &count, nullptr);
    std::vector<VkQueueFamilyProperties> families(count);
    vkGetPhysicalDeviceQueueFamilyProperties(physDevice, &count, families.data());

    for (uint32_t i = 0; i < count; i++) {
        if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            queueFamilyIndex = i;
            return true;
        }
    }
    LOG_ERROR("No graphics queue family found");
    return false;
}

static bool GetVulkanDeviceExtensions(AppXrSession& xr,
    std::vector<const char*>& deviceExtensions, std::vector<std::string>& extensionStorage,
    VkPhysicalDevice physDevice)
{
    PFN_xrGetVulkanDeviceExtensionsKHR pfn = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(xr.instance, "xrGetVulkanDeviceExtensionsKHR",
        (PFN_xrVoidFunction*)&pfn));

    uint32_t bufferSize = 0;
    pfn(xr.instance, xr.systemId, 0, &bufferSize, nullptr);
    std::string extStr(bufferSize, '\0');
    pfn(xr.instance, xr.systemId, bufferSize, &bufferSize, extStr.data());

    // Enumerate available device extensions
    uint32_t availCount = 0;
    vkEnumerateDeviceExtensionProperties(physDevice, nullptr, &availCount, nullptr);
    std::vector<VkExtensionProperties> availExts(availCount);
    vkEnumerateDeviceExtensionProperties(physDevice, nullptr, &availCount, availExts.data());

    auto isAvailable = [&](const char *name) -> bool {
        for (const auto& e : availExts) {
            if (strcmp(e.extensionName, name) == 0) return true;
        }
        return false;
    };

    // Phase 1: Build extensionStorage (all strings) first to avoid
    // dangling c_str() pointers from vector reallocation.
    extensionStorage.clear();
    size_t start = 0;
    for (size_t i = 0; i <= extStr.size(); i++) {
        if (i == extStr.size() || extStr[i] == ' ' || extStr[i] == '\0') {
            if (i > start) {
                std::string ext = extStr.substr(start, i - start);
                if (isAvailable(ext.c_str())) {
                    extensionStorage.push_back(ext);
                } else {
                    LOG_WARN("  Device ext UNAVAILABLE (skipping): %s", ext.c_str());
                }
            }
            start = i + 1;
        }
    }

    // Add optional extensions if available
    for (const auto& e : availExts) {
        if (strcmp(e.extensionName, "VK_KHR_portability_subset") == 0) {
            extensionStorage.push_back("VK_KHR_portability_subset");
        }
        if (strcmp(e.extensionName, VK_KHR_MAINTENANCE1_EXTENSION_NAME) == 0) {
            extensionStorage.push_back(VK_KHR_MAINTENANCE1_EXTENSION_NAME);
        }
    }
    // --lift-gpu: the IOSurface import / export extensions (ADR-053 P5 step E).
    if (g_liftProbe.gpu) {
        uint32_t n = 0;
        const char *const *names = dxr_test::LiftCpuProbe::GpuDeviceExtensions(&n);
        for (uint32_t i = 0; i < n; i++) {
            const bool have = std::find(extensionStorage.begin(), extensionStorage.end(), names[i]) !=
                              extensionStorage.end();
            if (!have && isAvailable(names[i])) {
                extensionStorage.push_back(names[i]);
            }
        }
    }

    // Phase 2: Build deviceExtensions pointers from final extensionStorage
    // (safe now since extensionStorage won't be modified again)
    for (const auto& name : extensionStorage) {
        deviceExtensions.push_back(name.c_str());
        LOG_INFO("  Device ext: %s", name.c_str());
    }

    return true;
}

static bool CreateVulkanDevice(VkPhysicalDevice physDevice, uint32_t queueFamilyIndex,
    const std::vector<const char*>& deviceExtensions, VkDevice& device, VkQueue& graphicsQueue)
{
    float queuePriority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo = {};
    queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = queueFamilyIndex;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &queuePriority;

    VkDeviceCreateInfo createInfo = {};
    createInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    createInfo.queueCreateInfoCount = 1;
    createInfo.pQueueCreateInfos = &queueInfo;
    createInfo.enabledExtensionCount = (uint32_t)deviceExtensions.size();
    createInfo.ppEnabledExtensionNames = deviceExtensions.data();

    VK_CHECK(vkCreateDevice(physDevice, &createInfo, nullptr, &device));
    vkGetDeviceQueue(device, queueFamilyIndex, 0, &graphicsQueue);
    LOG_INFO("Vulkan device created");
    return true;
}

/*!
 * Create OpenXR session WITH the cocoa_window_binding extension.
 * Chains XrCocoaWindowBindingCreateInfoDXR into session create info.
 */
//! (Re)read the runtime's rendering-mode table into the renderingMode* arrays
//! and the active index. Called after xrCreateSession and again on
//! XrEventDataRenderingModeChangedDXR and XrEventDataRenderingModeTableChangedDXR
//! (XR_DXR_display_info v27, ADR-066 C1): a live 3D-mode change re-describes
//! slot 1 (view count, tiles, scale, hardwareDisplay3D) under an unchanged
//! index, and the frame loop reads its tiling from these arrays (#2852).
static void EnumerateRenderingModes(AppXrSession &xr)
{
    if (xr.pfnEnumerateDisplayRenderingModesEXT && xr.session != XR_NULL_HANDLE) {
        uint32_t modeCount = 0;
        XrResult enumRes = xr.pfnEnumerateDisplayRenderingModesEXT(xr.session, 0, &modeCount, nullptr);
        if (XR_SUCCEEDED(enumRes) && modeCount > 0) {
            std::vector<XrDisplayRenderingModeInfoDXR> modes(modeCount);
            for (uint32_t i = 0; i < modeCount; i++) {
                modes[i].type = XR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR;
                modes[i].next = nullptr;
            }
            enumRes = xr.pfnEnumerateDisplayRenderingModesEXT(xr.session, modeCount, &modeCount, modes.data());
            if (XR_SUCCEEDED(enumRes)) {
                xr.renderingModeCount = modeCount > 8 ? 8 : modeCount;
                LOG_INFO("Display rendering modes (%u):", modeCount);
                for (uint32_t i = 0; i < xr.renderingModeCount; i++) {
                    strncpy(xr.renderingModeNames[i], modes[i].modeName, XR_MAX_SYSTEM_NAME_SIZE - 1);
                    xr.renderingModeNames[i][XR_MAX_SYSTEM_NAME_SIZE - 1] = '\0';
                    xr.renderingModeViewCounts[i] = modes[i].viewCount;
                    xr.renderingModeTileColumns[i] = modes[i].tileColumns;
                    xr.renderingModeTileRows[i] = modes[i].tileRows;
                    xr.renderingModeScaleX[i] = modes[i].viewScaleX;
                    xr.renderingModeScaleY[i] = modes[i].viewScaleY;
                    xr.renderingModeDisplay3D[i] = modes[i].hardwareDisplay3D ? true : false;
                    xr.renderingModeIsRequestable[i] = modes[i].isRequestable ? true : false;
                    // v13 initial-mode-sync: trust runtime-reported active mode.
                    if (modes[i].isActive) {
                        xr.currentModeIndex = modes[i].modeIndex;
                    }
                    LOG_INFO("  [%u] %s (views=%u, tiles=%ux%u, scale=%.2fx%.2f, 3D=%s)",
                        modes[i].modeIndex, modes[i].modeName,
                        modes[i].viewCount, modes[i].tileColumns, modes[i].tileRows,
                        modes[i].viewScaleX, modes[i].viewScaleY,
                        modes[i].hardwareDisplay3D ? "yes" : "no");
                }
                g_input.renderingModeCount = xr.renderingModeCount;
            }
        }
    }
}

static bool CreateSession(AppXrSession& xr, VkInstance vkInstance, VkPhysicalDevice physDevice,
    VkDevice device, uint32_t queueFamilyIndex)
{
    LOG_INFO("Creating OpenXR session with Vulkan binding + macOS window binding...");

    XrGraphicsBindingVulkanKHR vkBinding = {XR_TYPE_GRAPHICS_BINDING_VULKAN_KHR};
    vkBinding.instance = vkInstance;
    vkBinding.physicalDevice = physDevice;
    vkBinding.device = device;
    vkBinding.queueFamilyIndex = queueFamilyIndex;
    vkBinding.queueIndex = 0;

    // Chain the macOS window binding extension — pass our NSView to the runtime
    XrCocoaWindowBindingCreateInfoDXR macosBinding = {};
    macosBinding.type = XR_TYPE_COCOA_WINDOW_BINDING_CREATE_INFO_DXR;
    macosBinding.next = nullptr;
    macosBinding.viewHandle = (__bridge void *)g_metalView;

    // Optional transparent-background mode (spec v5). Pairs with the
    // RGBA(0,0,0,0) clear above so alpha<1 regions show the desktop.
    {
        const char *e = getenv("DISPLAYXR_TRANSPARENT_BG");
        if (e != nullptr && *e != '\0' && *e != '0') {
            macosBinding.transparentBackgroundEnabled = XR_TRUE;
            // Make our app-owned NSWindow non-opaque too — the runtime configures
            // the CAMetalLayer it presents into, but the NSWindow alpha is ours.
            if (g_window != nil) {
                [g_window setOpaque:NO];
                [g_window setBackgroundColor:[NSColor clearColor]];
            }
            LOG_INFO("Transparent background ENABLED (DISPLAYXR_TRANSPARENT_BG=1)");
        }
    }

    // Chain: sessionInfo -> vkBinding -> macosBinding
    if (xr.hasCocoaWindowBinding) {
        vkBinding.next = &macosBinding;
        LOG_INFO("Chaining XR_DXR_cocoa_window_binding with NSView %p", macosBinding.viewHandle);
    }

    XrSessionCreateInfo sessionInfo = {XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = &vkBinding;
    sessionInfo.systemId = xr.systemId;

    XR_CHECK(xrCreateSession(xr.instance, &sessionInfo, &xr.session));
    LOG_INFO("Session created%s", xr.hasCocoaWindowBinding ? " (with external window)" : "");

    // Enumerate available rendering modes (re-read on a live table change)
    EnumerateRenderingModes(xr);

    return true;
}

static bool CreateSpaces(AppXrSession& xr) {
    XrReferenceSpaceCreateInfo localSpaceInfo = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    localSpaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    localSpaceInfo.poseInReferenceSpace.orientation = {0, 0, 0, 1};
    localSpaceInfo.poseInReferenceSpace.position = {0, 0, 0};
    XR_CHECK(xrCreateReferenceSpace(xr.session, &localSpaceInfo, &xr.localSpace));

    XrReferenceSpaceCreateInfo viewSpaceInfo = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    viewSpaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    viewSpaceInfo.poseInReferenceSpace.orientation = {0, 0, 0, 1};
    viewSpaceInfo.poseInReferenceSpace.position = {0, 0, 0};
    XR_CHECK(xrCreateReferenceSpace(xr.session, &viewSpaceInfo, &xr.viewSpace));

    LOG_INFO("Reference spaces created");
    return true;
}

static bool CreateSwapchains(AppXrSession& xr) {
    uint32_t formatCount = 0;
    XR_CHECK(xrEnumerateSwapchainFormats(xr.session, 0, &formatCount, nullptr));
    std::vector<int64_t> formats(formatCount);
    XR_CHECK(xrEnumerateSwapchainFormats(xr.session, formatCount, &formatCount, formats.data()));

    // ADR-021 / INV-4.6: request an honest `_SRGB` colour swapchain. The runtime
    // lists B8G8R8A8_UNORM first, and since #1623 vk_native treats a UNORM
    // swapchain as holding LINEAR values and encodes it on output, so this
    // app's display-referred bytes would be encoded a second time (washed out).
    // dxr::ChooseColorSwapchainFormat() takes the advertised `_SRGB` sibling of
    // formats[0] (channel order kept); DXR_SWAPCHAIN_ENCODING=unorm restores the
    // old choice for A/B. Noting it is what makes dxr::RenderSceneLinear() --
    // and therefore the shaders' `uLinearize` -- follow the swapchain.
    const dxr::ColorFormatChoice colorChoice =
        dxr::ChooseColorSwapchainFormat(formats, dxr::ColorEncodingPreferenceFromEnvironment());
    int64_t selectedFormat = colorChoice.format;
    dxr::NoteColorSwapchainFormat(selectedFormat);
    if (colorChoice.fellBack) {
        LOG_WARN("[color] no `_SRGB` swapchain format satisfied the request; using %lld",
                 (long long)selectedFormat);
    }
    LOG_INFO("Selected swapchain format: %lld", (long long)selectedFormat);

    // Single SBS swapchain at native display resolution
    uint32_t scWidth = xr.displayPixelWidth;
    uint32_t scHeight = xr.displayPixelHeight;
    if (scWidth == 0 || scHeight == 0) {
        scWidth = xr.configViews[0].recommendedImageRectWidth * 2;
        scHeight = xr.configViews[0].recommendedImageRectHeight;
    }
    // INV-4.2 / ADR-066 Amendment 2: size ONCE at the worst case the runtime
    // states (XrDisplayRenderingWorstCaseDXR covers every declared entry of
    // every screen), so a live 3D-mode switch or a move to another screen
    // retiles into this same swapchain. The panel size above is the fallback
    // for a runtime that states none (display_info < v28).
    {
        const uint32_t startW = scWidth, startH = scHeight;
        XrDisplayRenderingWorstCaseDXR wc;
        if (DxrApplyRenderingWorstCase(xr.instance, xr.systemId, xr.hasDisplayInfoExt ? 1 : 0, 0, &scWidth, &scHeight, &wc)) {
            LOG_INFO("Swapchain at the runtime's worst case: atlas %ux%u (view %ux%u, %u views) -> %ux%u "
                     "(the panel size alone gave %ux%u)",
                     wc.maxAtlasWidthPixels, wc.maxAtlasHeightPixels, wc.maxViewWidthPixels,
                     wc.maxViewHeightPixels, wc.maxViewCount, scWidth, scHeight, startW, startH);
        } else {
            LOG_WARN("Runtime states no rendering worst case (XR_DXR_display_info < v28 or no display info): "
                     "swapchain %ux%u from the panel size", scWidth, scHeight);
        }
    }
    // Cap at max
    if (scWidth > xr.configViews[0].maxImageRectWidth) scWidth = xr.configViews[0].maxImageRectWidth;
    if (scHeight > xr.configViews[0].maxImageRectHeight) scHeight = xr.configViews[0].maxImageRectHeight;

    XrSwapchainCreateInfo swapchainInfo = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    swapchainInfo.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    swapchainInfo.format = selectedFormat;
    swapchainInfo.sampleCount = 1;
    swapchainInfo.width = scWidth;
    swapchainInfo.height = scHeight;
    swapchainInfo.faceCount = 1;
    swapchainInfo.arraySize = 1;
    swapchainInfo.mipCount = 1;

    XR_CHECK(xrCreateSwapchain(xr.session, &swapchainInfo, &xr.swapchain.swapchain));
    xr.swapchain.format = selectedFormat;
    xr.swapchain.width = scWidth;
    xr.swapchain.height = scHeight;

    uint32_t imageCount = 0;
    XR_CHECK(xrEnumerateSwapchainImages(xr.swapchain.swapchain, 0, &imageCount, nullptr));
    xr.swapchain.imageCount = imageCount;
    LOG_INFO("Swapchain: %ux%u, %u images", scWidth, scHeight, imageCount);

    return true;
}

static bool PollEvents(AppXrSession& xr) {
    XrEventDataBuffer event = {XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(xr.instance, &event) == XR_SUCCESS) {
        switch (event.type) {
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
            auto* stateEvent = (XrEventDataSessionStateChanged*)&event;
            xr.sessionState = stateEvent->state;

            switch (xr.sessionState) {
            case XR_SESSION_STATE_READY: {
                XrSessionBeginInfo beginInfo = {XR_TYPE_SESSION_BEGIN_INFO};
                beginInfo.primaryViewConfigurationType = xr.viewConfigType;
                if (XR_SUCCEEDED(xrBeginSession(xr.session, &beginInfo))) {
                    xr.sessionRunning = true;
                    LOG_INFO("Session running");
                }
                break;
            }
            case XR_SESSION_STATE_STOPPING:
                xrEndSession(xr.session);
                xr.sessionRunning = false;
                break;
            case XR_SESSION_STATE_EXITING:
            case XR_SESSION_STATE_LOSS_PENDING:
                xr.exitRequested = true;
                break;
            default:
                break;
            }
            break;
        }
        case (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR: {
            auto* modeEvent = (XrEventDataRenderingModeChangedDXR*)&event;
            // Re-read the table first (it can change with the mode); the
            // event's index stays authoritative.
            EnumerateRenderingModes(xr);
            LOG_INFO("Rendering mode changed: %u -> %u",
                modeEvent->previousModeIndex, modeEvent->currentModeIndex);
            xr.currentModeIndex = modeEvent->currentModeIndex;
            break;
        }
        case (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR: {
            // v27: the table changed under an unchanged active index (a live
            // 3D-mode change, ADR-066 C1). Re-read it and retile (#2852).
            auto* tableEvent = (XrEventDataRenderingModeTableChangedDXR*)&event;
            EnumerateRenderingModes(xr);
            xr.currentModeIndex = tableEvent->activeModeIndex;
            LOG_INFO("Rendering mode table changed (active %u)", tableEvent->activeModeIndex);
            break;
        }
        case (XrStructureType)XR_TYPE_EVENT_DATA_EYE_TRACKING_STATE_CHANGED_DXR: {
            // Edge-triggered tracking loss/recovery (#441 v14); HUD state
            // also refreshes per-frame from the XrViewEyeTrackingStateDXR chain.
            auto* etEvent = (XrEventDataEyeTrackingStateChangedDXR*)&event;
            LOG_INFO("Eye tracking state changed: isTracking=%s mode=%u",
                etEvent->isTracking == XR_TRUE ? "YES" : "NO",
                (uint32_t)etEvent->activeMode);
            xr.isEyeTracking = (etEvent->isTracking == XR_TRUE);
            break;
        }
        default:
            g_liftProbe.OnEvent(event);
            break;
        }
        event = {XR_TYPE_EVENT_DATA_BUFFER};
    }
    return true;
}

static bool BeginFrame(AppXrSession& xr, XrFrameState& frameState) {
    frameState = {XR_TYPE_FRAME_STATE};
    XrFrameWaitInfo waitInfo = {XR_TYPE_FRAME_WAIT_INFO};
    // DISPLAYXR_FRAME_STATS=1: frame interval, and the part of it the app
    // spent outside xrWaitFrame (its own work + xrLocateViews + xrEndFrame),
    // averaged and logged every 300 frames (the ADR-046 Amendment 3 cost
    // evidence).
    static const bool frameStats = []() {
        const char *e = getenv("DISPLAYXR_FRAME_STATS");
        return e != nullptr && e[0] == '1';
    }();
    static struct { uint32_t n = 0; double interval_ms = 0, busy_ms = 0, last_end = 0; } fs;
    const double tWait0 = frameStats ? CFAbsoluteTimeGetCurrent() : 0.0;
    XrResult result = xrWaitFrame(xr.session, &waitInfo, &frameState);
    if (frameStats) {
        const double now = CFAbsoluteTimeGetCurrent();
        if (fs.last_end > 0) {
            fs.interval_ms += (now - fs.last_end) * 1e3;
            fs.busy_ms += (tWait0 - fs.last_end) * 1e3;
            if (++fs.n == 300) {
                LOG_INFO("frame stats (300 frames): interval %.3f ms, busy outside xrWaitFrame %.3f ms",
                         fs.interval_ms / 300.0, fs.busy_ms / 300.0);
                fs.n = 0;
                fs.interval_ms = fs.busy_ms = 0;
            }
        }
        fs.last_end = now;
    }
    if (XR_FAILED(result)) { xr.exitRequested = true; return false; }

    XrFrameBeginInfo beginInfo = {XR_TYPE_FRAME_BEGIN_INFO};
    result = xrBeginFrame(xr.session, &beginInfo);
    if (XR_FAILED(result)) return false;
    return true;
}

static bool AcquireSwapchainImage(AppXrSession& xr, uint32_t& imageIndex) {
    XrSwapchainImageAcquireInfo acquireInfo = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrResult result = xrAcquireSwapchainImage(xr.swapchain.swapchain, &acquireInfo, &imageIndex);
    if (XR_FAILED(result)) return false;

    XrSwapchainImageWaitInfo waitInfo = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    waitInfo.timeout = XR_INFINITE_DURATION;
    result = xrWaitSwapchainImage(xr.swapchain.swapchain, &waitInfo);
    if (XR_FAILED(result)) {
        XrSwapchainImageReleaseInfo releaseInfo = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(xr.swapchain.swapchain, &releaseInfo);
        return false;
    }
    return true;
}

static bool ReleaseSwapchainImage(AppXrSession& xr) {
    XrSwapchainImageReleaseInfo releaseInfo = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    return XR_SUCCEEDED(xrReleaseSwapchainImage(xr.swapchain.swapchain, &releaseInfo));
}

// Vulkan-side state for the HUD upload path. Created once after we have
// the device + queue + command pool; reused every frame the HUD is visible.
struct HudVkUploader {
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDevice physDevice = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    dxr::VkFrameRing* ring = nullptr; // uploads go through ring->submitImmediate()
    VkBuffer stagingBuffer = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    uint8_t* stagingMapped = nullptr;
    VkDeviceSize stagingSize = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

// Pull the helper from the renderer.cpp-style pattern used elsewhere in this
// file (line 689 area). Defined here so we don't have to reorder the file.
static bool VkFindMemoryTypeForHud(VkPhysicalDevice phys, uint32_t typeBits,
                                   VkMemoryPropertyFlags props, uint32_t* outIndex) {
    VkPhysicalDeviceMemoryProperties memProps;
    vkGetPhysicalDeviceMemoryProperties(phys, &memProps);
    for (uint32_t i = 0; i < memProps.memoryTypeCount; i++) {
        if ((typeBits & (1u << i)) &&
            (memProps.memoryTypes[i].propertyFlags & props) == props) {
            *outIndex = i;
            return true;
        }
    }
    return false;
}

static bool InitializeHudVkUploader(HudVkUploader& up,
    VkDevice device, VkPhysicalDevice phys, VkQueue queue, dxr::VkFrameRing* ring,
    uint32_t width, uint32_t height)
{
    up.device = device;
    up.physDevice = phys;
    up.queue = queue;
    up.ring = ring;
    up.width = width;
    up.height = height;
    up.stagingSize = (VkDeviceSize)width * (VkDeviceSize)height * 4;

    VkBufferCreateInfo bi = {};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = up.stagingSize;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(device, &bi, nullptr, &up.stagingBuffer) != VK_SUCCESS) return false;

    VkMemoryRequirements memReqs;
    vkGetBufferMemoryRequirements(device, up.stagingBuffer, &memReqs);
    uint32_t memType = 0;
    if (!VkFindMemoryTypeForHud(phys, memReqs.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            &memType)) {
        return false;
    }
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = memReqs.size;
    ai.memoryTypeIndex = memType;
    if (vkAllocateMemory(device, &ai, nullptr, &up.stagingMemory) != VK_SUCCESS) return false;
    if (vkBindBufferMemory(device, up.stagingBuffer, up.stagingMemory, 0) != VK_SUCCESS) return false;
    if (vkMapMemory(device, up.stagingMemory, 0, up.stagingSize, 0, (void**)&up.stagingMapped) != VK_SUCCESS) return false;
    return true;
}

static void CleanupHudVkUploader(HudVkUploader& up) {
    if (up.stagingMapped) { vkUnmapMemory(up.device, up.stagingMemory); up.stagingMapped = nullptr; }
    if (up.stagingMemory) { vkFreeMemory(up.device, up.stagingMemory, nullptr); up.stagingMemory = VK_NULL_HANDLE; }
    if (up.stagingBuffer) { vkDestroyBuffer(up.device, up.stagingBuffer, nullptr); up.stagingBuffer = VK_NULL_HANDLE; }
}

// Upload CPU pixels into a HUD swapchain image. Transitions UNDEFINED →
// TRANSFER_DST_OPTIMAL → SHADER_READ_ONLY_OPTIMAL on release. The runtime's
// vk_native compositor expects the image in SHADER_READ_ONLY_OPTIMAL layout
// after xrReleaseSwapchainImage so it can sample from it.
static bool UploadHudPixels(HudVkUploader& up, VkImage hudImage,
                            const void* pixels, uint32_t rowPitch)
{
    if (rowPitch == up.width * 4) {
        memcpy(up.stagingMapped, pixels, up.stagingSize);
    } else {
        const uint8_t* src = (const uint8_t*)pixels;
        for (uint32_t y = 0; y < up.height; y++) {
            memcpy(up.stagingMapped + (size_t)y * up.width * 4,
                   src + (size_t)y * rowPitch,
                   up.width * 4);
        }
    }

    // A HUD upload is a one-off (only when the HUD text changes — see the
    // caller), so it takes the ring's one sanctioned blocking path: its own
    // command buffer + fence, allocated once. The wait also keeps the single
    // staging buffer safe to rewrite next time.
    VkResult r = up.ring->submitImmediate([&](VkCommandBuffer cmd) {
        VkImageMemoryBarrier b = {};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = hudImage;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &b);

        VkBufferImageCopy region = {};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {up.width, up.height, 1};
        vkCmdCopyBufferToImage(cmd, up.stagingBuffer, hudImage,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            0, 0, nullptr, 0, nullptr, 1, &b);
    });
    return r == VK_SUCCESS;
}

// ============================================================================
// #1581 quad-layer probe
// ============================================================================

// Fill one static 256x256 RGBA image and hand it to a swapchain (acquire /
// fill / release once; the layers reference the released image every frame —
// the same lifecycle the GL and Metal probes use, so the three are comparable).
//
// Every feature here exists to make a specific defect visible in the atlas
// dump, so do not "tidy" it into a symmetric pattern:
//   - 8 px opaque WHITE border  -> the quad's exact extent, so its width can
//                                  be MEASURED in tile pixels and compared
//                                  against the fov the app was handed.
//   - four distinct corner blocks (TL red, TR green, BL blue, BR yellow)
//                                  -> catches a transpose or a 180 deg flip
//                                     that a mirror-symmetric pattern hides.
//   - a large "Q" with its tail at the BOTTOM-RIGHT
//                                  -> catches a Y flip (tail moves to the
//                                     top) and a UV transpose (tail moves to
//                                     the left).
//   - 24 px coloured checker      -> filtering / scale sanity.
//   - bottom-left quadrant at alpha 128 (STRAIGHT alpha)
//                                  -> the alpha blend: the cube must show
//                                     through it.
//
// Rows are authored TOP-DOWN (row 0 = the image's top) and uploaded with
// vkCmdCopyBufferToImage, so uv.y = 0 is the top — the same mapping the GL
// probe gets from glTexSubImage2D and the Metal one from replaceRegion.
// ============================================================================
// XR_DXR_cursor_depth v5 — a custom cursor sprite for the runtime to draw
// ============================================================================

// DISPLAYXR_CURSOR_DEPTH_SPRITE=custom: a 64x64 cyan ring with a centre dot
// (hotspot = the centre), dark-edged so it reads over the white cube. Filled
// once (acquire / fill / release) through the HUD uploader; the runtime
// samples the last released image every frame, as STRAIGHT alpha. `_SRGB`
// when offered: the bytes are display-referred. Row 0 = the top (Vulkan).
static bool CreateCursorSprite(AppXrSession& xr, VkDevice device, VkPhysicalDevice phys, VkQueue queue,
                               dxr::VkFrameRing* ring)
{
    const uint32_t S = 64;
    uint32_t formatCount = 0;
    xrEnumerateSwapchainFormats(xr.session, 0, &formatCount, nullptr);
    std::vector<int64_t> formats(formatCount);
    xrEnumerateSwapchainFormats(xr.session, formatCount, &formatCount, formats.data());
    int64_t fmt = 0;
    const int64_t preferred[] = {(int64_t)VK_FORMAT_R8G8B8A8_SRGB, (int64_t)VK_FORMAT_B8G8R8A8_SRGB,
                                 (int64_t)VK_FORMAT_R8G8B8A8_UNORM, (int64_t)VK_FORMAT_B8G8R8A8_UNORM};
    for (int64_t pref : preferred) {
        for (int64_t f : formats) {
            if (f == pref && fmt == 0) fmt = pref;
        }
    }
    if (fmt == 0) return false;
    const bool bgra = fmt == (int64_t)VK_FORMAT_B8G8R8A8_SRGB || fmt == (int64_t)VK_FORMAT_B8G8R8A8_UNORM;

    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                     XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    sci.format = fmt;
    sci.sampleCount = 1;
    sci.width = S;
    sci.height = S;
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(xr.session, &sci, &xr.cursorSpriteSwapchain))) {
        return false;
    }
    uint32_t n = 0;
    xrEnumerateSwapchainImages(xr.cursorSpriteSwapchain, 0, &n, nullptr);
    std::vector<XrSwapchainImageVulkanKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    if (n == 0 || XR_FAILED(xrEnumerateSwapchainImages(xr.cursorSpriteSwapchain, n, &n,
                                                       (XrSwapchainImageBaseHeader*)imgs.data()))) {
        return false;
    }
    XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t idx = 0;
    if (XR_FAILED(xrAcquireSwapchainImage(xr.cursorSpriteSwapchain, &ai, &idx))) {
        return false;
    }
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(xr.cursorSpriteSwapchain, &wi);

    std::vector<uint8_t> buf((size_t)S * S * 4);
    auto cover = [](float d, float r0, float r1) { // 1 inside [r0, r1], 1-px soft edges
        const float a = std::min(d - r0 + 0.5f, r1 - d + 0.5f);
        return a <= 0.0f ? 0.0f : (a >= 1.0f ? 1.0f : a);
    };
    for (uint32_t y = 0; y < S; y++) {
        for (uint32_t x = 0; x < S; x++) {
            const float d = hypotf((float)x + 0.5f - S * 0.5f, (float)y + 0.5f - S * 0.5f);
            const float ring = std::max(cover(d, 21.0f, 27.0f), cover(d, 0.0f, 5.0f)); // cyan
            const float edge = std::max(cover(d, 19.5f, 28.5f), cover(d, 0.0f, 6.5f)); // dark rim
            uint8_t *px = &buf[((size_t)y * S + x) * 4];
            // Straight alpha: cyan where the ring is, near-black rim.
            const uint8_t r = 0, g = (uint8_t)(220.0f * ring), b = (uint8_t)(255.0f * ring);
            px[0] = bgra ? b : r;
            px[1] = g;
            px[2] = bgra ? r : b;
            px[3] = (uint8_t)(255.0f * std::max(ring, edge));
        }
    }

    HudVkUploader up = {};
    bool ok = InitializeHudVkUploader(up, device, phys, queue, ring, S, S) &&
              UploadHudPixels(up, imgs[idx].image, buf.data(), S * 4);
    CleanupHudVkUploader(up);

    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(xr.cursorSpriteSwapchain, &ri);
    if (ok) {
        LOG_INFO("Cursor sprite swapchain created: %ux%u, format %lld (cyan ring, hotspot = centre)", S, S,
                 (long long)fmt);
    }
    return ok;
}

static bool CreateAndFillQuadTexture(AppXrSession& xr, uint32_t size,
                                     VkDevice device, VkPhysicalDevice phys,
                                     VkQueue queue, VkCommandPool pool)
{
    // Pick an RGBA8 UNORM format if the runtime offers one: the bytes below
    // are authored linear, and an _SRGB view would re-encode them.
    uint32_t formatCount = 0;
    if (XR_FAILED(xrEnumerateSwapchainFormats(xr.session, 0, &formatCount, nullptr)) ||
        formatCount == 0) {
        return false;
    }
    std::vector<int64_t> formats(formatCount);
    if (XR_FAILED(xrEnumerateSwapchainFormats(xr.session, formatCount, &formatCount,
                                              formats.data()))) {
        return false;
    }
    int64_t selectedFormat = formats[0];
    const int64_t preferred[] = {(int64_t)VK_FORMAT_R8G8B8A8_UNORM,
                                 (int64_t)VK_FORMAT_R8G8B8A8_SRGB,
                                 (int64_t)VK_FORMAT_B8G8R8A8_UNORM};
    bool picked = false;
    for (int64_t pref : preferred) {
        for (int64_t f : formats) {
            if (f == pref) { selectedFormat = pref; picked = true; break; }
        }
        if (picked) break;
    }
    const bool bgra = (selectedFormat == (int64_t)VK_FORMAT_B8G8R8A8_UNORM);
    LOG_INFO("Quad probe swapchain format: %lld (%s)", (long long)selectedFormat,
             bgra ? "BGRA8" : "RGBA8");

    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT |
                     XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                     XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    sci.format = selectedFormat;
    sci.sampleCount = 1;
    sci.width = size;
    sci.height = size;
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(xr.session, &sci, &g_quadSwapchain))) {
        return false;
    }

    uint32_t n = 0;
    xrEnumerateSwapchainImages(g_quadSwapchain, 0, &n, nullptr);
    std::vector<XrSwapchainImageVulkanKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
    if (n == 0 || XR_FAILED(xrEnumerateSwapchainImages(g_quadSwapchain, n, &n,
                                                       (XrSwapchainImageBaseHeader*)imgs.data()))) {
        return false;
    }

    XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t idx = 0;
    if (XR_FAILED(xrAcquireSwapchainImage(g_quadSwapchain, &ai, &idx))) {
        return false;
    }
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(g_quadSwapchain, &wi);

    const size_t stride = (size_t)size * 4;
    const size_t bytes = stride * size;
    uint8_t* buf = (uint8_t*)malloc(bytes);
    if (buf == nullptr) {
        XrSwapchainImageReleaseInfo rr = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(g_quadSwapchain, &rr);
        return false;
    }

    auto put = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        uint8_t* px = buf + (size_t)y * stride + (size_t)x * 4;
        if (bgra) { px[0] = b; px[1] = g; px[2] = r; }
        else      { px[0] = r; px[1] = g; px[2] = b; }
        px[3] = a;
    };

    const float fs = (float)size;
    const uint32_t border = 8;
    const uint32_t corner = size / 5;

    // Ring + tail geometry for the "Q" (normalized, origin top-left).
    const float cx = 0.47f * fs, cy = 0.46f * fs;
    const float rOut = 0.28f * fs, rIn = 0.175f * fs;
    const float tx0 = 0.56f * fs, ty0 = 0.60f * fs;   // tail start (inside the ring)
    const float tx1 = 0.80f * fs, ty1 = 0.86f * fs;   // tail end (bottom-right)
    const float tailHalf = 0.035f * fs;

    for (uint32_t y = 0; y < size; y++) {
        for (uint32_t x = 0; x < size; x++) {
            // Coloured checker base (same RGB values as the GL/Metal probes).
            bool check = (((x / 24) + (y / 24)) & 1) != 0;
            uint8_t r = check ? 120 : 25;
            uint8_t g = check ? 185 : 75;
            uint8_t b = check ? 190 : 100;

            // Corner blocks, inside the border.
            const bool left = (x >= border && x < border + corner);
            const bool right = (x + border + corner >= size && x + border < size);
            const bool top = (y >= border && y < border + corner);
            const bool bottom = (y + border + corner >= size && y + border < size);
            if (left && top)          { r = 255; g = 0;   b = 0;   }  // TL red
            else if (right && top)    { r = 40;  g = 210; b = 40;  }  // TR green
            else if (left && bottom)  { r = 0;   g = 60;  b = 255; }  // BL blue
            else if (right && bottom) { r = 235; g = 220; b = 20;  }  // BR yellow

            // The "Q": black ring + a tail running to the bottom-right.
            const float dx = (float)x - cx, dy = (float)y - cy;
            const float d = sqrtf(dx * dx + dy * dy);
            bool ink = (d <= rOut && d >= rIn);
            if (!ink) {
                // Distance from the point to the tail segment.
                const float sx = tx1 - tx0, sy = ty1 - ty0;
                const float px = (float)x - tx0, py = (float)y - ty0;
                float t = (px * sx + py * sy) / (sx * sx + sy * sy);
                t = t < 0.0f ? 0.0f : (t > 1.0f ? 1.0f : t);
                const float qx = px - t * sx, qy = py - t * sy;
                ink = sqrtf(qx * qx + qy * qy) <= tailHalf;
            }
            if (ink) { r = 15; g = 15; b = 15; }

            // Bottom-left quadrant at half alpha (STRAIGHT alpha bytes).
            uint8_t a = (x < size / 2 && y >= size / 2) ? 128 : 255;

            // Opaque white border last, so it is never punched by the alpha
            // quadrant — it is the measurement fiducial.
            if (x < border || y < border || x + border >= size || y + border >= size) {
                r = g = b = 255;
                a = 255;
            }

            put(x, y, r, g, b, a);
        }
    }

    // --- Upload: host-visible staging buffer -> vkCmdCopyBufferToImage. The
    // image is left in SHADER_READ_ONLY_OPTIMAL, which is what the vk_native
    // compositor samples a released swapchain image from (same contract as
    // UploadHudPixels above).
    bool ok = false;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    do {
        VkBufferCreateInfo bci = {};
        bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bci.size = bytes;
        bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(device, &bci, nullptr, &staging) != VK_SUCCESS) break;

        VkMemoryRequirements memReqs;
        vkGetBufferMemoryRequirements(device, staging, &memReqs);
        uint32_t memType = 0;
        if (!VkFindMemoryTypeForHud(phys, memReqs.memoryTypeBits,
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                &memType)) {
            break;
        }
        VkMemoryAllocateInfo mai = {};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = memReqs.size;
        mai.memoryTypeIndex = memType;
        if (vkAllocateMemory(device, &mai, nullptr, &stagingMem) != VK_SUCCESS) break;
        if (vkBindBufferMemory(device, staging, stagingMem, 0) != VK_SUCCESS) break;

        void* mapped = nullptr;
        if (vkMapMemory(device, stagingMem, 0, bytes, 0, &mapped) != VK_SUCCESS) break;
        memcpy(mapped, buf, bytes);
        vkUnmapMemory(device, stagingMem);

        VkCommandBufferAllocateInfo ca = {};
        ca.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ca.commandPool = pool;
        ca.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ca.commandBufferCount = 1;
        if (vkAllocateCommandBuffers(device, &ca, &cmd) != VK_SUCCESS) break;

        VkCommandBufferBeginInfo bi = {};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &bi);

        VkImageMemoryBarrier b = {};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = imgs[idx].image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        b.srcAccessMask = 0;
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);

        VkBufferImageCopy region = {};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {size, size, 1};
        vkCmdCopyBufferToImage(cmd, staging, imgs[idx].image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);

        vkEndCommandBuffer(cmd);
        VkSubmitInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        if (vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS) break;
        vkQueueWaitIdle(queue);
        ok = true;
    } while (false);

    if (cmd != VK_NULL_HANDLE) vkFreeCommandBuffers(device, pool, 1, &cmd);
    if (stagingMem != VK_NULL_HANDLE) vkFreeMemory(device, stagingMem, nullptr);
    if (staging != VK_NULL_HANDLE) vkDestroyBuffer(device, staging, nullptr);
    free(buf);

    g_quadVkImage = imgs[idx].image;
    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(g_quadSwapchain, &ri);
    g_quadTexSize = size;
    return ok;
}

static bool EndFrame(AppXrSession& xr, XrTime displayTime,
    const XrCompositionLayerProjectionView* views, uint32_t viewCount = 2) {
    XrCompositionLayerProjection projectionLayer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projectionLayer.space = xr.localSpace;
    projectionLayer.viewCount = viewCount;
    projectionLayer.views = views;

    const XrCompositionLayerBaseHeader* layers[] = {
        (XrCompositionLayerBaseHeader*)&projectionLayer
    };

    XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
    endInfo.displayTime = displayTime;
    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    endInfo.layerCount = 1;
    endInfo.layers = layers;
    return XR_SUCCEEDED(xrEndFrame(xr.session, &endInfo));
}

// #1581 — the DXR_TEST_QUAD variant of EndFrame: the same projection layer,
// plus three XrCompositionLayerQuad layers on the one probe texture. Kept as a
// separate function so the default (no DXR_TEST_QUAD) path above is untouched.
static bool EndFrameWithQuads(AppXrSession& xr, XrTime displayTime,
    const XrCompositionLayerProjectionView* views, uint32_t viewCount) {
    XrCompositionLayerProjection projectionLayer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projectionLayer.space = xr.localSpace;
    projectionLayer.viewCount = viewCount;
    projectionLayer.views = views;

    const XrCompositionLayerBaseHeader* layers[8] = {
        (XrCompositionLayerBaseHeader*)&projectionLayer
    };
    uint32_t layerCount = 1;

    XrCompositionLayerQuad quadA = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerQuad quadB = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerQuad quadC = {XR_TYPE_COMPOSITION_LAYER_QUAD};

    XrSwapchainSubImage sub = {};
    sub.swapchain = g_quadSwapchain;
    sub.imageRect.offset = {0, 0};
    sub.imageRect.extent = {(int32_t)g_quadTexSize, (int32_t)g_quadTexSize};
    sub.imageArrayIndex = 0;

    // Everything is sized and placed in units of the CANVAS, not in absolute
    // metres: a 3D display's Kooima frustum is narrow and strongly off-axis
    // vertically, so absolute-metre poses that read fine on an HMD land
    // off-tile here. Fractions of the canvas keep all three quads inside both
    // tiles on any display, which is what makes the picture judgeable.
    const float cw = (g_input.canvasWidthM > 0.01f) ? g_input.canvasWidthM : 0.44f;
    const float ch = (g_input.canvasHeightM > 0.01f) ? g_input.canvasHeightM : 0.24f;

    // (A) LOCAL space, axis-aligned, both eyes, STRAIGHT alpha. This is the
    // measurement quad: LOCAL is the same space the projection layer's view
    // poses are submitted in, so the expected projected width is exactly
    // computable from xrLocateViews (see [QUAD-EXPECT]). Also the alpha and
    // stereo-disparity probe.
    quadA.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quadA.space = xr.localSpace;
    quadA.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quadA.subImage = sub;
    quadA.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    quadA.pose.position = {kQuadAx * cw, kQuadAy * ch, kQuadAz * ch};
    quadA.size = {kQuadFracA * ch, kQuadFracA * ch};
    layers[layerCount++] = (XrCompositionLayerBaseHeader*)&quadA;

    // (B) LOCAL space, yawed -15 deg about up, both eyes, and deliberately
    // WITHOUT the source-alpha bit — the OPAQUE_COVER case (its half-alpha
    // quadrant reads brighter than (A)'s — expected).
    const float halfYaw = -15.0f * 0.5f * (float)M_PI / 180.0f;
    quadB.layerFlags = 0;
    quadB.space = xr.localSpace;
    quadB.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quadB.subImage = sub;
    quadB.pose.orientation = {0.0f, sinf(halfYaw), 0.0f, cosf(halfYaw)};
    quadB.pose.position = {0.45f * cw, -0.29f * ch, -0.5f * ch};
    quadB.size = {kQuadFracB * ch, kQuadFracB * ch};
    layers[layerCount++] = (XrCompositionLayerBaseHeader*)&quadB;

    // (C) LEFT EYE ONLY — its absence from the right-hand tile is the
    // eye-visibility check.
    //
    // LOCAL, not VIEW, and that is a finding rather than a preference: a
    // VIEW-space layer pose comes out of oxr_session_frame_end's handle_space
    // HEAD-RELATIVE, but every other layer pose — and the projection view
    // poses the camera is built from — is resolved into the head xdev's
    // TRACKING frame, in which the head sits ~1.6 m up. So a VIEW-space quad
    // lands ~1.6 m below everything else and falls straight out of the
    // frustum. This is a pre-existing cross-backend space bug (#1584 confirmed
    // it on Metal, and D3D11 has it too), not a #1581 regression.
    quadC.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quadC.space = xr.localSpace;
    quadC.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
    quadC.subImage = sub;
    quadC.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    quadC.pose.position = {-0.379f * cw, -0.311f * ch, 0.0f};
    quadC.size = {kQuadFracC * ch, kQuadFracC * ch};
    layers[layerCount++] = (XrCompositionLayerBaseHeader*)&quadC;

    XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
    endInfo.displayTime = displayTime;
    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    endInfo.layerCount = layerCount;
    endInfo.layers = layers;
    return XR_SUCCEEDED(xrEndFrame(xr.session, &endInfo));
}

static void CleanupOpenXR(AppXrSession& xr) {
    g_liftProbe.Shutdown();
    if (xr.cursorSpriteSwapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(xr.cursorSpriteSwapchain);
    }
    if (xr.swapchain.swapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(xr.swapchain.swapchain);
    }
    if (xr.viewSpace != XR_NULL_HANDLE) xrDestroySpace(xr.viewSpace);
    if (xr.localSpace != XR_NULL_HANDLE) xrDestroySpace(xr.localSpace);
    if (xr.session != XR_NULL_HANDLE) xrDestroySession(xr.session);
    if (xr.instance != XR_NULL_HANDLE) xrDestroyInstance(xr.instance);
}

// ============================================================================
// Main
// ============================================================================

static void SignalHandler(int sig) {
    (void)sig;
    g_running = false;
}

// Poll keyboard/mouse forwarded by the service over IPC (#48). When the app runs
// OOP, the service window owns input focus, so the app's own NSWindow gets no
// events — these arrive via XR_DXR_spatial_workspace instead and drive the SAME
// g_input state the in-process NSEvent path does. No-op in-process (the enumerate
// call requires an IPC-mode session and returns an error otherwise).
static void PollForwardedInput(AppXrSession& xr) {
    if (xr.pfnEnumerateWorkspaceInputEventsEXT == nullptr) {
        return;
    }
    // Drag origin for left-button camera rotation; INT32_MIN = not dragging.
    static int32_t lastDragX = INT32_MIN, lastDragY = INT32_MIN;

    XrWorkspaceInputEventDXR events[16];
    uint32_t count = 0;
    XrResult r = xr.pfnEnumerateWorkspaceInputEventsEXT(xr.session, 16, &count, events);
    if (XR_FAILED(r)) {
        return;
    }

    // A successful enumerate means this is an IPC/service session (it returns
    // XR_ERROR_FEATURE_UNSUPPORTED in-process, and fails before the session is
    // begun). In service mode the service owns the on-screen render window and
    // ignores the app's cocoa-bound view, so the app's own window is redundant
    // and stays blank — hide it once (#48). Main thread (called from main loop).
    static bool hidRedundantWindow = false;
    if (!hidRedundantWindow) {
        hidRedundantWindow = true;
        if (g_window != nil) {
            [g_window orderOut:nil];
            [g_window setIsVisible:NO];
            LOG_INFO("Service mode: hid the app's redundant window (service owns the render window)");
        }
    }
    for (uint32_t i = 0; i < count; i++) {
        const XrWorkspaceInputEventDXR& e = events[i];
        switch (e.eventType) {
        case XR_WORKSPACE_INPUT_EVENT_KEY_DXR: {
            // vkCode is a Win32 VK code (#2782): letters arrive as 'A'..'Z';
            // digits, space and Esc equal their characters. ApplyCharKey takes
            // the lower-case character the in-process NSEvent path reads.
            uint32_t vk = e.key.vkCode;
            unichar ch = (vk >= 'A' && vk <= 'Z') ? (unichar)(vk - 'A' + 'a') : (unichar)vk;
            ApplyCharKey(ch, e.key.isDown != 0, false);
            break;
        }
        case XR_WORKSPACE_INPUT_EVENT_POINTER_MOTION_DXR: {
            bool leftHeld = (e.pointerMotion.buttonMask & 1u) != 0;
            int32_t cx = e.pointerMotion.cursorX, cy = e.pointerMotion.cursorY;
            if (leftHeld) {
                if (lastDragX != INT32_MIN) {
                    // Cursor is window-space (y-up): the y delta is the negation
                    // of NSEvent.deltaY, so pitch ADDS dy to match the in-process
                    // sign (yaw matches deltaX directly).
                    float dx = (float)(cx - lastDragX);
                    float dy = (float)(cy - lastDragY);
                    g_input.yaw   -= dx * 0.005f;
                    g_input.pitch += dy * 0.005f;
                    if (g_input.pitch > 1.4f) g_input.pitch = 1.4f;
                    if (g_input.pitch < -1.4f) g_input.pitch = -1.4f;
                }
                lastDragX = cx;
                lastDragY = cy;
            } else {
                lastDragX = INT32_MIN; // button released between motion events
            }
            break;
        }
        case XR_WORKSPACE_INPUT_EVENT_POINTER_DXR:
            if (e.pointer.button == 1 && e.pointer.isDown == 0) {
                lastDragX = INT32_MIN; // left mouse up ends the drag
            }
            break;
        case XR_WORKSPACE_INPUT_EVENT_SCROLL_DXR:
            ApplyScrollFactor(e.scroll.deltaY, e.scroll.modifiers);
            break;
        default: break;
        }
    }
}

int main(int argc, char** argv) {
    // Stylus mode: `--stylus` flag or DXR_STYLUS=1. The extension is enabled
    // at xrCreateInstance only when asked for.
    g_stylusMode = dxr::StylusRequested(argc, (const char *const *)argv);
    g_liftProbe.enabled = dxr_test::LiftCpuProbe::Requested(argc, argv);
    g_liftProbe.gpu = g_liftProbe.enabled && dxr_test::LiftCpuProbe::RequestedGpu(argc, argv);
    // Ensure logs appear immediately even when piped
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    signal(SIGINT, SignalHandler);
    signal(SIGTERM, SignalHandler);

    LOG_INFO("=== Sim Cube OpenXR + External macOS Window ===");

    // #1581 quad layers.
    {
        const char* e = getenv("DXR_TEST_QUAD");
        g_quadTest = (e != NULL && e[0] != '\0' && e[0] != '0');
        if (g_quadTest) {
            // The HUD is a window-space layer drawn AFTER the quads; keep it
            // off so the atlas dump is unambiguous. (It is already off by
            // default in this app — this makes the guarantee explicit.)
            g_input.hudVisible = false;
            LOG_INFO("DXR_TEST_QUAD=1 — submitting 3 XrCompositionLayerQuad layers "
                     "(axis-aligned, yawed, LEFT-eye-only)");
        }
    }

    // Initial rendering mode is sourced from the runtime via v13 `isActive`
    // (set during xrEnumerateDisplayRenderingModesDXR). Fallback is mode 1
    // (default of xr.currentModeIndex).

    // Step 1: Initialize OpenXR FIRST — xrGetSystemProperties needs only
    // instance + system id, and returns the panel desktop position the window
    // below is created at (INV-1.3 ordering: instance → system → properties
    // → window → session).
    AppXrSession xr = {};
    if (!InitializeOpenXR(xr)) {
        LOG_ERROR("OpenXR initialization failed");
        return 1;
    }

    // Step 2: Create the macOS window (app owns it) on the 3D panel
    g_windowW = 1280;
    g_windowH = 720;
    if (!CreateMacOSWindow(g_windowW, g_windowH, xr.displayScreenLeft, xr.displayScreenTop)) {
        LOG_ERROR("Failed to create macOS window");
        return 1;
    }

    // Update g_windowW/H to actual drawable pixel dimensions (Retina-aware).
    // The initial 1280x720 are in points; the Vulkan surface uses pixel dimensions.
    {
        NSSize contentSize = [[g_window contentView] bounds].size;
        CGFloat backingScale = [g_window backingScaleFactor];
        g_windowW = (uint32_t)(contentSize.width * backingScale);
        g_windowH = (uint32_t)(contentSize.height * backingScale);
        LOG_INFO("Window drawable size: %ux%u (points: %.0fx%.0f, scale: %.1f)",
                 g_windowW, g_windowH, contentSize.width, contentSize.height, (float)backingScale);
    }

    if (!GetVulkanGraphicsRequirements(xr)) {
        CleanupOpenXR(xr);
        return 1;
    }

    // Step 3: Create Vulkan instance + device
    VkInstance vkInstance = VK_NULL_HANDLE;
    if (!CreateVulkanInstance(xr, vkInstance)) {
        CleanupOpenXR(xr);
        return 1;
    }

    VkPhysicalDevice physDevice = VK_NULL_HANDLE;
    if (!GetVulkanPhysicalDevice(xr, vkInstance, physDevice)) {
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        return 1;
    }

    std::vector<const char*> deviceExtensions;
    std::vector<std::string> extensionStorage;
    if (!GetVulkanDeviceExtensions(xr, deviceExtensions, extensionStorage, physDevice)) {
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        return 1;
    }
    uint32_t queueFamilyIndex = 0;
    if (!FindGraphicsQueueFamily(physDevice, queueFamilyIndex)) {
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        return 1;
    }

    VkDevice vkDevice = VK_NULL_HANDLE;
    VkQueue graphicsQueue = VK_NULL_HANDLE;
    if (!CreateVulkanDevice(physDevice, queueFamilyIndex, deviceExtensions, vkDevice, graphicsQueue)) {
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        return 1;
    }

    g_liftProbe.SetVulkan(physDevice, vkDevice, graphicsQueue, queueFamilyIndex);

    // Step 4: Create OpenXR session WITH the external window binding
    if (!CreateSession(xr, vkInstance, physDevice, vkDevice, queueFamilyIndex)) {
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
        CleanupOpenXR(xr);
        return 1;
    }

    if (!CreateSpaces(xr) || !CreateSwapchains(xr)) {
        CleanupOpenXR(xr);
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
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

    // Step 5: Enumerate swapchain images + init renderer
    std::vector<XrSwapchainImageVulkanKHR> swapchainImages;
    {
        uint32_t count = xr.swapchain.imageCount;
        swapchainImages.resize(count, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
        xrEnumerateSwapchainImages(xr.swapchain.swapchain, count, &count,
            (XrSwapchainImageBaseHeader*)swapchainImages.data());
    }

    VkFormat colorFormat = (VkFormat)xr.swapchain.format;
    VkRenderer vkRenderer = {};
    if (!InitializeVkRenderer(vkRenderer, vkDevice, physDevice, graphicsQueue, queueFamilyIndex, colorFormat)) {
        CleanupOpenXR(xr);
        vkRenderer.ring.destroy(); // a partial init may have created it; free before the device
        vkDestroyDevice(vkDevice, nullptr);
        vkDestroyInstance(vkInstance, nullptr);
        return 1;
    }
    if (xr.cursorDepthRuntimeDraw && xr.cursorDepthCustomSprite &&
        !CreateCursorSprite(xr, vkDevice, physDevice, graphicsQueue, &vkRenderer.ring)) {
        LOG_WARN("Cursor sprite swapchain creation failed - using the runtime's default look");
        xr.cursorDepthCustomSprite = false;
    }

    // XR_DXR_cursor_depth (ADR-046): the displayxr-common helper. enable(0)
    // (extension off / opted out) leaves it inert: no structs, no OS cursor.
    dxr::CursorDepth cursor;
    cursor.enable(xr.hasCursorDepthExt ? xr.cursorDepthSpecVersion : 0);
    cursor.setWindowCocoa((__bridge void *)g_metalView);
    cursor.setCursorHeight(kCursorHeight);
    cursor.setWantPlacement(true); // the diagnostics below
    // The OS-cursor hand-off, as the user sees it: hidden exactly while the
    // runtime reports willDraw (#1952: also false after a compositor
    // refusal). First 12 transitions only - never per frame.
    cursor.onDepthCursorShownChanged([](bool shown) {
        static int logged = 0;
        if (logged < 12) {
            logged++;
            LOG_INFO("cursor_depth: OS cursor %s", shown ? "HIDDEN (depth cursor drawn)" : "SHOWN");
        }
    });
    if (!xr.cursorDepthRuntimeDraw) {
        cursor.setDrawMode(dxr::CursorDepth::DrawMode::App);
        cursor.setFootprintBodyOffset(dxr::kCursorCenteredBodyOffset); // our crosshair is centred
    } else if (xr.cursorDepthCustomSprite) {
        cursor.setSprite(xr.cursorSpriteSwapchain, {0.5f, 0.5f}, 0.01f); // ring: hotspot = centre, 1 cm
    }
    // XR_DXR_cursor_depth v7 (ADR-046 Amendment 3): DISPLAYXR_CURSOR_DEPTH_SOURCE=
    // measured shows the stereo photo and lets the runtime measure its
    // disparity. dxr::CursorDepth (displayxr-common v2.29.0) predates spec v7,
    // so the source struct is chained by hand ahead of the helper below.
    bool cursorDepthMeasured = false;
    if (const char *src = getenv("DISPLAYXR_CURSOR_DEPTH_SOURCE"); src != nullptr && strcmp(src, "measured") == 0) {
        if (xr.hasCursorDepthExt && xr.cursorDepthSpecVersion >= 7) {
            cursorDepthMeasured = true;
        } else {
            LOG_WARN("DISPLAYXR_CURSOR_DEPTH_SOURCE=measured needs XR_DXR_cursor_depth v7 (have v%u)",
                     xr.cursorDepthSpecVersion);
        }
    }
    {
        const char *sp = getenv("DISPLAYXR_STEREO_PHOTO");
        g_vkPhoto.on = cursorDepthMeasured || (sp != nullptr && sp[0] == '1');
        g_vkPhoto.format = colorFormat;
        const char *an = getenv("DISPLAYXR_STEREO_PHOTO_ANIMATE");
        g_vkPhoto.animate = an != nullptr && an[0] == '1';
    }
    LOG_INFO("XR_DXR_cursor_depth source: %s", cursorDepthMeasured ? "MEASURED DISPARITY" : "app hit test");
    XrCursorDepthSourceDXR measuredSource = {XR_TYPE_CURSOR_DEPTH_SOURCE_DXR};
    measuredSource.source = XR_CURSOR_DEPTH_SOURCE_MEASURED_DISPARITY_DXR;
    if (!cursorDepthMeasured) {
        cursor.setRayCast([&vkRenderer](const dxr::CursorRay &r) -> std::optional<float> {
            float t;
            return RayHitCube(r.origin, r.dir, vkRenderer.cubeRotation, t) ? std::optional<float>(t) : std::nullopt;
        });
    }
    if (const char *fx = getenv("DISPLAYXR_CURSOR_DEPTH_UV")) { // scripted cursor for headless verification
        float fu, fv;
        if (sscanf(fx, "%f,%f", &fu, &fv) == 2) cursor.setPointerUV(fu, fv);
    }

    {
        uint32_t count = xr.swapchain.imageCount;
        LOG_INFO("Creating framebuffers: %u images, %ux%u", count, xr.swapchain.width, xr.swapchain.height);
        std::vector<VkImage> images(count);
        for (uint32_t i = 0; i < count; i++) {
            images[i] = swapchainImages[i].image;
        }
        g_vkPhoto.images = images; // XR_DXR_cursor_depth v7 test content
        if (!CreateSwapchainFramebuffers(vkRenderer, images.data(), count,
            xr.swapchain.width, xr.swapchain.height, colorFormat)) {
            CleanupVkRenderer(vkRenderer);
            CleanupOpenXR(xr);
            vkDestroyDevice(vkDevice, nullptr);
            vkDestroyInstance(vkInstance, nullptr);
            return 1;
        }
        LOG_INFO("Framebuffers created OK");
    }

    // HUD window-space layer swapchain (XR_EXT_window_space_layer).
    XrHudSwapchain hudSwapchain;
    HudRendererMacOS hudRenderer = {};
    HudVkUploader hudUploader = {};
    std::vector<VkImage> hudVkImages;
    bool hudReady = false;
    if (CreateHudSwapchain(xr.session, HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT, hudSwapchain)) {
        std::vector<XrSwapchainImageVulkanKHR> hudVk(hudSwapchain.imageCount,
            {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
        if (XR_SUCCEEDED(xrEnumerateSwapchainImages(hudSwapchain.swapchain,
                hudSwapchain.imageCount, &hudSwapchain.imageCount,
                (XrSwapchainImageBaseHeader*)hudVk.data()))) {
            hudVkImages.resize(hudSwapchain.imageCount);
            for (uint32_t i = 0; i < hudSwapchain.imageCount; i++) {
                hudVkImages[i] = hudVk[i].image;
            }
            if (InitializeHudRenderer(hudRenderer, HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT) &&
                InitializeHudVkUploader(hudUploader, vkDevice, physDevice,
                    graphicsQueue, &vkRenderer.ring,
                    HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT)) {
                hudReady = true;
                LOG_INFO("HUD window-space layer ready (%ux%u, %u images, format %lld)",
                    HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT, hudSwapchain.imageCount,
                    (long long)hudSwapchain.format);
            } else {
                LOG_WARN("HUD initialization failed - HUD disabled");
            }
        } else {
            LOG_WARN("Failed to enumerate HUD swapchain images - HUD disabled");
        }
    } else {
        LOG_WARN("Failed to create HUD swapchain - HUD disabled");
    }

    // === Workspace chrome self-test (#48) ===
    // With DXR_WORKSPACE_CHROME=1, act as a minimal workspace controller and
    // decorate our OWN window with a title bar, to exercise the macOS chrome
    // composite path (comp_multi_workspace + session_render_chrome_overlay)
    // end-to-end without a separate controller app. The real shell is a separate
    // controller; this is the runtime-side verification vehicle.
    XrSwapchain chromeSwapchain = XR_NULL_HANDLE;
    if (xr.hasSpatialWorkspaceExt && getenv("DXR_WORKSPACE_CHROME") != nullptr) {
        PFN_xrActivateSpatialWorkspaceDXR pfnActivate = nullptr;
        PFN_xrEnumerateWorkspaceClientsDXR pfnEnumClients = nullptr;
        PFN_xrCreateWorkspaceClientChromeSwapchainDXR pfnCreateChrome = nullptr;
        PFN_xrSetWorkspaceClientChromeLayoutDXR pfnSetLayout = nullptr;
        xrGetInstanceProcAddr(xr.instance, "xrActivateSpatialWorkspaceDXR", (PFN_xrVoidFunction*)&pfnActivate);
        xrGetInstanceProcAddr(xr.instance, "xrEnumerateWorkspaceClientsDXR", (PFN_xrVoidFunction*)&pfnEnumClients);
        xrGetInstanceProcAddr(xr.instance, "xrCreateWorkspaceClientChromeSwapchainDXR",
            (PFN_xrVoidFunction*)&pfnCreateChrome);
        xrGetInstanceProcAddr(xr.instance, "xrSetWorkspaceClientChromeLayoutDXR",
            (PFN_xrVoidFunction*)&pfnSetLayout);

        if (pfnActivate && pfnEnumClients && pfnCreateChrome && pfnSetLayout) {
            XrResult wret = pfnActivate(xr.session);
            LOG_INFO("[chrome-test] activate workspace: %d", (int)wret);

            // Single client → our own id is clients[0].
            uint32_t cc = 0;
            pfnEnumClients(xr.session, 0, &cc, nullptr);
            XrWorkspaceClientId selfId = 0;
            if (cc > 0) {
                std::vector<XrWorkspaceClientId> ids(cc);
                if (XR_SUCCEEDED(pfnEnumClients(xr.session, cc, &cc, ids.data())) && cc > 0) {
                    selfId = ids[0];
                }
            }
            LOG_INFO("[chrome-test] self client id=%llu (count=%u)", (unsigned long long)selfId, cc);

            const uint32_t CW = 512, CH = 64;
            XrWorkspaceChromeSwapchainCreateInfoDXR cci = {XR_TYPE_WORKSPACE_CHROME_SWAPCHAIN_CREATE_INFO_DXR};
            cci.format = (int64_t)VK_FORMAT_R8G8B8A8_UNORM;
            cci.width = CW;
            cci.height = CH;
            cci.sampleCount = 1;
            cci.mipCount = 1;
            XrResult cret = pfnCreateChrome(xr.session, selfId, &cci, &chromeSwapchain);
            LOG_INFO("[chrome-test] create chrome swapchain: %d", (int)cret);

            if (XR_SUCCEEDED(cret) && chromeSwapchain != XR_NULL_HANDLE) {
                uint32_t n = 0;
                xrEnumerateSwapchainImages(chromeSwapchain, 0, &n, nullptr);
                std::vector<XrSwapchainImageVulkanKHR> cimgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_VULKAN_KHR});
                xrEnumerateSwapchainImages(chromeSwapchain, n, &n, (XrSwapchainImageBaseHeader*)cimgs.data());
                uint32_t idx = 0;
                XrSwapchainImageAcquireInfo acq = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                if (n > 0 && XR_SUCCEEDED(xrAcquireSwapchainImage(chromeSwapchain, &acq, &idx))) {
                    XrSwapchainImageWaitInfo wait = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                    wait.timeout = XR_INFINITE_DURATION;
                    xrWaitSwapchainImage(chromeSwapchain, &wait);
                    // Opaque cyan-ish bar so it reads clearly over the cube.
                    ClearVkImageToColor(vkDevice, graphicsQueue, vkRenderer.commandPool,
                        cimgs[idx].image, 0.10f, 0.55f, 0.90f, 0.90f);
                    XrSwapchainImageReleaseInfo rel = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                    xrReleaseSwapchainImage(chromeSwapchain, &rel);
                    LOG_INFO("[chrome-test] chrome image %u cleared + released", idx);
                }

                // A title bar glued to the window's top edge, 80% width.
                XrWorkspaceChromeLayoutDXR lay = {XR_TYPE_WORKSPACE_CHROME_LAYOUT_DXR};
                lay.poseInClient.orientation.w = 1.0f;
                lay.poseInClient.position.x = 0.0f;
                lay.poseInClient.position.y = -0.02f; // 2 cm below the top edge
                lay.poseInClient.position.z = 0.0f;
                lay.sizeMeters.width = 0.20f;
                lay.sizeMeters.height = 0.03f;
                lay.followsWindowOrient = XR_FALSE;
                lay.anchorToWindowTopEdge = XR_TRUE;
                lay.widthAsFractionOfWindow = 0.8f;
                XrResult lret = pfnSetLayout(xr.session, selfId, &lay);
                LOG_INFO("[chrome-test] set chrome layout: %d", (int)lret);
            }

            // --- Phase 2: session-global overlay (green bar, bottom-center) + cursor (magenta) ---
            PFN_xrCreateWorkspaceOverlaySwapchainDXR pfnCreateOverlay = nullptr;
            PFN_xrSetWorkspaceOverlayDXR pfnSetOverlay = nullptr;
            PFN_xrCreateWorkspaceCursorSwapchainDXR pfnCreateCursor = nullptr;
            PFN_xrSetWorkspaceCursorDXR pfnSetCursor = nullptr;
            xrGetInstanceProcAddr(xr.instance, "xrCreateWorkspaceOverlaySwapchainDXR",
                (PFN_xrVoidFunction*)&pfnCreateOverlay);
            xrGetInstanceProcAddr(xr.instance, "xrSetWorkspaceOverlayDXR", (PFN_xrVoidFunction*)&pfnSetOverlay);
            xrGetInstanceProcAddr(xr.instance, "xrCreateWorkspaceCursorSwapchainDXR",
                (PFN_xrVoidFunction*)&pfnCreateCursor);
            xrGetInstanceProcAddr(xr.instance, "xrSetWorkspaceCursorDXR", (PFN_xrVoidFunction*)&pfnSetCursor);

            if (pfnCreateOverlay && pfnSetOverlay) {
                XrWorkspaceOverlaySwapchainCreateInfoDXR oci = {XR_TYPE_WORKSPACE_OVERLAY_SWAPCHAIN_CREATE_INFO_DXR};
                oci.format = (int64_t)VK_FORMAT_R8G8B8A8_UNORM;
                oci.width = 256; oci.height = 48; oci.sampleCount = 1; oci.mipCount = 1;
                XrSwapchain ovSc = XR_NULL_HANDLE;
                XrResult ocr = pfnCreateOverlay(xr.session, &oci, &ovSc);
                LOG_INFO("[chrome-test] create overlay swapchain: %d", (int)ocr);
                if (XR_SUCCEEDED(ocr) && ovSc != XR_NULL_HANDLE) {
                    FillWorkspaceSwapchain(ovSc, vkDevice, graphicsQueue, vkRenderer.commandPool,
                        0.10f, 0.80f, 0.30f, 0.90f); // green
                    XrWorkspaceOverlayInfoDXR oin = {XR_TYPE_WORKSPACE_OVERLAY_INFO_DXR};
                    oin.swapchain = ovSc;
                    oin.anchor = {0.5f, 0.95f};   // bottom-center of display
                    oin.pivot = {0.5f, 1.0f};     // sprite bottom-center on the anchor
                    oin.sizeMeters = {0.12f, 0.025f};
                    oin.visible = XR_TRUE;
                    oin.overlayId = 0;
                    LOG_INFO("[chrome-test] set overlay: %d", (int)pfnSetOverlay(xr.session, &oin));
                }
            }
            if (pfnCreateCursor && pfnSetCursor) {
                XrWorkspaceCursorSwapchainCreateInfoDXR cci2 = {XR_TYPE_WORKSPACE_CURSOR_SWAPCHAIN_CREATE_INFO_DXR};
                cci2.format = (int64_t)VK_FORMAT_R8G8B8A8_UNORM;
                cci2.width = 32; cci2.height = 32; cci2.sampleCount = 1; cci2.mipCount = 1;
                XrSwapchain curSc = XR_NULL_HANDLE;
                XrResult ccr = pfnCreateCursor(xr.session, &cci2, &curSc);
                LOG_INFO("[chrome-test] create cursor swapchain: %d", (int)ccr);
                if (XR_SUCCEEDED(ccr) && curSc != XR_NULL_HANDLE) {
                    FillWorkspaceSwapchain(curSc, vkDevice, graphicsQueue, vkRenderer.commandPool,
                        0.95f, 0.10f, 0.85f, 0.95f); // magenta
                    XrWorkspaceCursorInfoDXR cin = {XR_TYPE_WORKSPACE_CURSOR_INFO_DXR};
                    cin.swapchain = curSc;
                    cin.hotSpot = {0.0f, 0.0f}; // top-left hot point
                    cin.sizeMeters = 0.012f;
                    cin.visible = XR_TRUE;
                    LOG_INFO("[chrome-test] set cursor: %d", (int)pfnSetCursor(xr.session, &cin));
                }
            }
        } else {
            LOG_WARN("[chrome-test] workspace chrome PFNs not all resolved - skipping");
        }
    }

    g_input.viewParams.virtualDisplayHeight = 0.24f;
    g_input.initialVirtualDisplayHeight = g_input.viewParams.virtualDisplayHeight;
    g_input.nominalViewerZ = xr.nominalViewerZ;

    LOG_INFO("=== Entering main loop ===");
    LOG_INFO("Controls: WASD=move, Mouse=look, Scroll=zoom, Space=reset, V=Mode, 1/2/3=SBS/anaglyph/blend, Shift+Tab=HUD, Cmd+Ctrl+F=fullscreen, ESC=quit");
    LOG_INFO("          V=Mode, Shift+Tab=HUD, 1/2/3=SBS/Ana/Blend, ESC=quit");

    // Known issue: during window resize, [NSApp sendEvent:] enters a modal
    // tracking loop that blocks this while loop, freezing animation and frame
    // submission until the mouse is released. Two approaches were tried:
    //
    //  1. CFRunLoopTimer on kCFRunLoopCommonModes — fires during resize
    //     tracking but caused "Unknown failure" from the OpenXR loader
    //     (C++ exception escaping from the DisplayXR runtime).
    //
    //  2. Dedicated render pthread — same "Unknown failure". The DisplayXR
    //     runtime throws when OpenXR frame-loop calls (xrWaitFrame /
    //     xrBeginFrame / xrEndFrame) run on a thread other than the one
    //     that created the session. Even starting the session on the main
    //     thread first did not help.
    //
    // The simple while-loop works reliably; resize just pauses animation.

    auto lastTime = std::chrono::high_resolution_clock::now();

    while (g_running && !xr.exitRequested) {
        PumpMacOSEvents();
        PollForwardedInput(xr); // OOP: keyboard/mouse forwarded by the service (#48)

        auto now = std::chrono::high_resolution_clock::now();
        float deltaTime = std::chrono::duration<float>(now - lastTime).count();
        lastTime = now;

        // Performance stats
        g_frameCount++;
        g_avgFrameTime = g_avgFrameTime * 0.95 + deltaTime * 0.05;

        // Test knob: move the window once, at frame DXR_TEST_WINDOW_MOVE_FRAME
        // (default 300), to DXR_TEST_WINDOW_RECT2 — exercises a segment table
        // change (split -> single, or the reverse) in one run.
        {
            static long moveFrame = -2;
            if (moveFrame == -2) {
                const char *mf = getenv("DXR_TEST_WINDOW_MOVE_FRAME");
                moveFrame = getenv("DXR_TEST_WINDOW_RECT2") != nullptr ? (mf != nullptr ? atol(mf) : 300) : -1;
            }
            if (moveFrame >= 0 && (long)g_frameCount == moveFrame) {
                (void)ApplyTestWindowRect("DXR_TEST_WINDOW_RECT2");
            }
        }

        // #1581: create + fill the quad probe texture once the session runs.
        if (g_quadTest && !g_quadActive && g_frameCount >= kQuadActivationFrame) {
            static bool quadAttempted = false;
            if (!quadAttempted) {
                quadAttempted = true;
                g_quadActive = CreateAndFillQuadTexture(xr, 256, vkDevice, physDevice,
                                                        graphicsQueue, vkRenderer.commandPool);
                LOG_INFO("Quad probe texture %s (256x256, VkImage %p)",
                         g_quadActive ? "ready" : "FAILED", (void*)g_quadVkImage);
            }
        }

        UpdateCameraMovement(g_input, deltaTime, xr.displayHeightM);

        vkRenderer.cubeRotation += deltaTime * 0.5f;
        if (vkRenderer.cubeRotation > 2.0f * 3.14159265f)
            vkRenderer.cubeRotation -= 2.0f * 3.14159265f;

        // Rendering mode requests (V=cycle next, 0-8=jump absolute) go through
        // displayxr-common's dxr::ModeSwitch::step() — the same sequencer the
        // Windows apps drive via XrSessionUpdateModeSwitch: it eases
        // g_input.viewParams.ipdFactor around the switch and says on which frame
        // to call xrRequestDisplayRenderingModeDXR (README "Smooth 2D<->3D
        // transitions"). The runtime owns the current mode; the
        // XrEventDataRenderingModeChangedDXR event updates xr.currentModeIndex.
        {
            int32_t want = -1;
            if (g_input.cycleRenderingModeRequested) {
                g_input.cycleRenderingModeRequested = false;
                want = dxr::ModeSwitch::cycleTarget(xr.currentModeIndex, xr.renderingModeCount);
            }
            if (g_input.absoluteRenderingModeRequested >= 0) {
                want = g_input.absoluteRenderingModeRequested;
                g_input.absoluteRenderingModeRequested = -1;
            }
            if (xr.sessionRunning) {
                const int32_t knob = g_modeSwitchKnob.poll(deltaTime, xr.currentModeIndex, xr.renderingModeCount,
                                                           xr.renderingModeViewCounts);
                if (knob >= 0) want = knob;
            }
            const bool canRequest = xr.session != XR_NULL_HANDLE && xr.pfnRequestDisplayRenderingModeEXT;
            const bool wasActive = g_modeSwitch.active();
            const dxr::ModeSwitchFrame f = g_modeSwitch.step(
                deltaTime, canRequest ? want : -1, xr.renderingModeCount, xr.renderingModeViewCounts,
                xr.currentModeIndex, g_input.viewParams.steadyIpdFactor);
            g_input.viewParams.ipdFactor = f.ipd;
            if (f.fire && canRequest)
                xr.pfnRequestDisplayRenderingModeEXT(xr.session, f.mode);
            if (g_modeSwitchKnob.tracing() && (wasActive || g_modeSwitch.active()))
                LOG_INFO("ModeSwitch trace: dt=%.4f ipd=%.4f fire=%d mode=%u current=%u", deltaTime, f.ipd,
                         (int)f.fire, f.mode, xr.currentModeIndex);
        }

        // Handle eye tracking mode toggle (T key)
        if (g_input.eyeTrackingModeToggleRequested) {
            g_input.eyeTrackingModeToggleRequested = false;
            if (xr.pfnRequestEyeTrackingModeEXT && xr.session != XR_NULL_HANDLE) {
                XrEyeTrackingModeDXR newMode = (xr.activeEyeTrackingMode == XR_EYE_TRACKING_MODE_MANAGED_DXR)
                    ? XR_EYE_TRACKING_MODE_MANUAL_DXR : XR_EYE_TRACKING_MODE_MANAGED_DXR;
                XrResult etResult = xr.pfnRequestEyeTrackingModeEXT(xr.session, newMode);
                LOG_INFO("Eye tracking mode -> %s (%s)",
                    newMode == XR_EYE_TRACKING_MODE_MANUAL_DXR ? "MANUAL" : "MANAGED",
                    XR_SUCCEEDED(etResult) ? "OK" : "unsupported");
            }
        }

        PollEvents(xr);

        if (xr.sessionRunning && g_liftProbe.Tick(xr.session)) {
            xrRequestExitSession(xr.session); // DISPLAYXR_LIFT_PROBE_FRAMES reached
        }

        if (xr.sessionRunning) {
            XrFrameState frameState;
            if (BeginFrame(xr, frameState)) {
                // Stylus mode: sync + locate the pen in the views' space.
                if (g_stylusMode) {
                    dxr::StylusUpdate(g_stylus, xr.session, xr.localSpace, frameState.predictedDisplayTime,
                                      XR_NULL_HANDLE);
                    dxr::StylusBuildDraws(g_stylus, 1.0f, g_stylusDraws);
                }
                bool rendered = false;
                bool display3D = (xr.currentModeIndex < xr.renderingModeCount)
                    ? xr.renderingModeDisplay3D[xr.currentModeIndex] : true;

                // Get N-view mode info from enumerated rendering modes
                uint32_t modeViewCount = (xr.currentModeIndex < xr.renderingModeCount)
                    ? xr.renderingModeViewCounts[xr.currentModeIndex] : 2;
                uint32_t tileColumns = (xr.currentModeIndex < xr.renderingModeCount)
                    ? xr.renderingModeTileColumns[xr.currentModeIndex] : 2;
                uint32_t tileRows = (xr.currentModeIndex < xr.renderingModeCount)
                    ? xr.renderingModeTileRows[xr.currentModeIndex] : 1;
                int eyeCount = display3D ? (int)modeViewCount : 1;

                // ADR-041: the projection layer must carry EVERY view
                // xrLocateViews returns, not just the ones the active mode
                // renders. That count is the view configuration's, so the array
                // can be sized here; the locate below narrows it if it ever
                // disagrees. Render eyeCount tiles, submit locatedCount views.
                uint32_t locatedCount = xr.configViews.empty()
                    ? (uint32_t)eyeCount : (uint32_t)xr.configViews.size();
                if (eyeCount > (int)locatedCount) eyeCount = (int)locatedCount;

                // Dynamic arrays for N-view rendering
                std::vector<XrCompositionLayerProjectionView> projectionViews(locatedCount, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});

                if (frameState.shouldRender) {
                    XrViewLocateInfo locateInfo = {XR_TYPE_VIEW_LOCATE_INFO};
                    locateInfo.viewConfigurationType = xr.viewConfigType;
                    locateInfo.displayTime = frameState.predictedDisplayTime;
                    locateInfo.space = xr.localSpace;

                    XrViewState viewState = {XR_TYPE_VIEW_STATE};

                    // Chain eye tracking state (v6)
                    XrViewEyeTrackingStateDXR eyeTrackingState = {};
                    eyeTrackingState.type = (XrStructureType)XR_TYPE_VIEW_EYE_TRACKING_STATE_DXR;
                    viewState.next = &eyeTrackingState;

                    // XR_DXR_view_rig (#396 W7): drive the runtime rig matching
                    // the app's current mode (C selects the rig) with the app's
                    // tunables — the runtime owns the window resolve and the
                    // Kooima math, and returns render-ready XrView{pose, fov}.
                    // Per-locate semantics: chain the rig on every consume
                    // locate. The raw result struct (chained behind the eye
                    // tracking state) feeds the HUD's display-space eye readout.
                    const bool useRig =
                        xr.hasViewRigExt && xr.displayWidthM > 0 && xr.displayHeightM > 0;
                    const bool rigCamera = useRig && g_input.cameraMode;
                    XrCameraRigDXR cameraRig = {XR_TYPE_CAMERA_RIG_DXR};
                    XrDisplayRigDXR displayRig = {XR_TYPE_DISPLAY_RIG_DXR};
                    XrViewDisplayRawDXR viewRigRaw = {XR_TYPE_VIEW_DISPLAY_RAW_DXR};
                    XrPosef rigPose = {{0, 0, 0, 1}, {0, 0, 0}};
                    if (useRig) {
                        quat_from_yaw_pitch(g_input.yaw, g_input.pitch, &rigPose.orientation);
                        rigPose.position = {g_input.cameraPosX, g_input.cameraPosY, g_input.cameraPosZ};
                        if (rigCamera) {
                            cameraRig.pose = rigPose;
                            cameraRig.ipdFactor = g_input.viewParams.ipdFactor;
                            cameraRig.parallaxFactor = g_input.viewParams.parallaxFactor;
                            cameraRig.convergenceDiopters = g_input.viewParams.invConvergenceDistance;
                            cameraRig.verticalFov =
                                2.0f * atanf(CAMERA_HALF_TAN_VFOV / g_input.viewParams.zoomFactor);
                            // metersToVirtual carries the eye scale the C-toggle
                            // converter derived from the display rig, so the
                            // camera rig reproduces the display rig exactly.
                            cameraRig.metersToVirtual = g_input.viewParams.cameraM2v;
                            locateInfo.next = &cameraRig;
                        } else {
                            displayRig.pose = rigPose;
                            displayRig.virtualDisplayHeight =
                                g_input.viewParams.virtualDisplayHeight / g_input.viewParams.scaleFactor;
                            displayRig.ipdFactor = g_input.viewParams.ipdFactor;
                            displayRig.parallaxFactor = g_input.viewParams.parallaxFactor;
                            displayRig.perspectiveFactor = g_input.viewParams.perspectiveFactor;
                            locateInfo.next = &displayRig;
                        }
                        eyeTrackingState.next = &viewRigRaw;
                    }

                    // Multi-screen M3 (XR_DXR_display_info v22): when the window
                    // spans displays the runtime hands out one view set per
                    // display; which views belong to which display (and its
                    // segment rect) comes back here. Same recipe as
                    // cube_handle_metal_macos.
                    XrViewActivityStateDXR viewActivity = {XR_TYPE_VIEW_ACTIVITY_STATE_DXR};
                    XrViewDisplayBindingDXR viewBindingStorage[4] = {};
                    XrViewDisplayBindingsDXR viewBindings = {XR_TYPE_VIEW_DISPLAY_BINDINGS_DXR};
                    viewBindings.bindingCapacityInput = 4;
                    viewBindings.bindings = viewBindingStorage;
                    viewBindings.next = viewState.next;
                    viewActivity.next = &viewBindings;
                    viewState.next = &viewActivity;

                    // XR_DXR_cursor_depth (ADR-046): pointer UV, the footprint
                    // hit test against the previous locate's views (a frame
                    // late, which the runtime's filter absorbs), and the hint /
                    // draw-request / state structs on both chains. Inert when
                    // the extension is off.
                    if (cursorDepthMeasured && cursor.enabled()) {
                        measuredSource.next = locateInfo.next;
                        locateInfo.next = &measuredSource;
                    }
                    cursor.chain(locateInfo, viewState);

                    uint32_t viewCount = (uint32_t)xr.configViews.size();
                    std::vector<XrView> views(viewCount, {XR_TYPE_VIEW});

                    XrResult locResult = xrLocateViews(xr.session, &locateInfo,
                        &viewState, viewCount, &viewCount, views.data());

                    if (cursor.enabled() && XR_SUCCEEDED(locResult)) {
                        const bool d3 = (xr.currentModeIndex < xr.renderingModeCount)
                            ? xr.renderingModeDisplay3D[xr.currentModeIndex] : true;
                        // Hides / shows the OS cursor; remembers the views for next frame.
                        cursor.afterLocate(views.data(), d3 ? (modeViewCount < viewCount ? modeViewCount : viewCount) : 1);

                        // App mode: we draw the crosshair from the placement.
                        const XrCursorDepthPlacementDXR &placement = cursor.placement();
                        g_cursorDraw.active = cursor.appShouldDraw();
                        static uint64_t measuredLogFrame = 0;
                        if (cursorDepthMeasured && cursor.pointerInCanvas() && (++measuredLogFrame % 60) == 30) {
                            LOG_INFO("cursor_depth measured: uv=(%.3f,%.3f) target=%.4f disparity=%.4f active=%d "
                                     "willDraw=%d",
                                     cursor.hint().cursorUV.x, cursor.hint().cursorUV.y, placement.targetDisparity,
                                     placement.disparity, (int)placement.isActive, (int)cursor.drawState().willDraw);
                        }
                        g_cursorDraw.pose = placement.pose;
                        g_cursorDraw.height = placement.height;

                        static int willDrawLogged = 0;
                        if (cursor.runtimeDraws() && willDrawLogged < 3 && cursor.pointerInCanvas()) {
                            static int lastWillDraw = -1;
                            if ((int)cursor.drawState().willDraw != lastWillDraw) {
                                lastWillDraw = (int)cursor.drawState().willDraw;
                                willDrawLogged++;
                                LOG_INFO("cursor_depth: runtime willDraw=%s (uv=%.3f,%.3f disparity=%.3f)",
                                         cursor.drawState().willDraw ? "TRUE" : "FALSE", cursor.hint().cursorUV.x,
                                         cursor.hint().cursorUV.y, placement.disparity);
                            }
                        }
                        static int cursorLogged = 0;
                        if (placement.isActive && cursor.hint().hasContent && cursorLogged < 3) {
                            cursorLogged++;
                            LOG_INFO("cursor_depth: uv=(%.3f,%.3f) target=%.3f disparity=%.3f h=%.4f pos=(%.3f,%.3f,%.3f)",
                                     cursor.hint().cursorUV.x, cursor.hint().cursorUV.y, placement.targetDisparity,
                                     placement.disparity, placement.height, placement.pose.position.x,
                                     placement.pose.position.y, placement.pose.position.z);
                        }
                    }

                    // Multi-screen M3: render EVERY view set (the sum is
                    // activeViewCount), each set's local view j into tile j at
                    // that display's segment rect (placed below once the tile
                    // size is known).
                    const bool routedViews = XR_SUCCEEDED(locResult) && display3D &&
                                             xr.viewConfigType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR &&
                                             viewBindings.bindingCountOutput > 0 &&
                                             viewBindings.bindingCountOutput <= 4;
                    if (routedViews) {
                        int routedEyes = 0;
                        for (uint32_t b = 0; b < viewBindings.bindingCountOutput; b++) {
                            const int end = (int)(viewBindingStorage[b].firstView + viewBindingStorage[b].viewCount);
                            if (end > routedEyes) routedEyes = end;
                        }
                        if (routedEyes > (int)locatedCount) routedEyes = (int)locatedCount;
                        if (routedEyes > (int)viewCount) routedEyes = (int)viewCount;
                        if (routedEyes > 0) eyeCount = routedEyes;
                    }
                    {
                        static std::string lastBindings;
                        std::string now = routedViews ? "routed" : "single";
                        for (uint32_t b = 0; routedViews && b < viewBindings.bindingCountOutput; b++) {
                            const XrViewDisplayBindingDXR &vb = viewBindingStorage[b];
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
                    // client area in meters) — the physical_height_m the
                    // Kooima/rig math runs on, which the C-toggle converter must
                    // match (windowed → smaller than the display).
                    if (useRig && viewRigRaw.canvasSizeMeters.height > 0.0f) {
                        g_input.canvasWidthM = viewRigRaw.canvasSizeMeters.width;
                        g_input.canvasHeightM = viewRigRaw.canvasSizeMeters.height;
                    }
                    if (XR_SUCCEEDED(locResult) &&
                        (viewState.viewStateFlags & XR_VIEW_STATE_POSITION_VALID_BIT) &&
                        (viewState.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT))
                    {
                        // Save display-space eye positions for the HUD. Under
                        // the rig, views[] carries render-ready world eyes —
                        // the raw channel (XrViewDisplayRawDXR) keeps the HUD
                        // readout in display space.
                        xr.eyeCount = modeViewCount;
                        if (useRig && viewRigRaw.eyeCountOutput > 0) {
                            for (uint32_t v = 0; v < viewRigRaw.eyeCountOutput && v < 8; v++) {
                                xr.eyePositions[v][0] = viewRigRaw.rawEyes[v].x;
                                xr.eyePositions[v][1] = viewRigRaw.rawEyes[v].y;
                                xr.eyePositions[v][2] = viewRigRaw.rawEyes[v].z;
                            }
                        } else {
                            for (uint32_t v = 0; v < viewCount && v < 8; v++) {
                                xr.eyePositions[v][0] = views[v].pose.position.x;
                                xr.eyePositions[v][1] = views[v].pose.position.y;
                                xr.eyePositions[v][2] = views[v].pose.position.z;
                            }
                        }

                        xr.isEyeTracking = (eyeTrackingState.isTracking == XR_TRUE);
                        xr.activeEyeTrackingMode = (uint32_t)eyeTrackingState.activeMode;
                        xr.eyeTrackingActive = xr.isEyeTracking;

                        // Compute render dims for SBS single-swapchain.
                        // Scale depends on current output mode (may change at runtime):
                        float scaleX = (xr.currentModeIndex < xr.renderingModeCount)
                            ? xr.renderingModeScaleX[xr.currentModeIndex] : 0.5f;
                        float scaleY = (xr.currentModeIndex < xr.renderingModeCount)
                            ? xr.renderingModeScaleY[xr.currentModeIndex] : 0.5f;
                        xr.recommendedViewScaleX = scaleX;
                        xr.recommendedViewScaleY = scaleY;

                        uint32_t maxTileW = tileColumns > 0 ? xr.swapchain.width / tileColumns : xr.swapchain.width;
                        uint32_t maxTileH = tileRows > 0 ? xr.swapchain.height / tileRows : xr.swapchain.height;
                        uint32_t renderW, renderH;
                        if (!display3D) {
                            renderW = g_windowW;
                            renderH = g_windowH;
                            if (renderW > xr.swapchain.width) renderW = xr.swapchain.width;
                            if (renderH > xr.swapchain.height) renderH = xr.swapchain.height;
                        } else {
                            renderW = (uint32_t)(g_windowW * scaleX);
                            renderH = (uint32_t)(g_windowH * scaleY);
                            if (renderW > maxTileW) renderW = maxTileW;
                            if (renderH > maxTileH) renderH = maxTileH;
                        }
                        g_renderW = renderW;
                        g_renderH = renderH;

                        // --- Consume the runtime's render-ready XrView{pose, fov} ---
                        // (#396 W7) Only clip policy (near/far + the GL→[0,1]
                        // depth remap) stays app-side, by design (fov is
                        // clip-independent). Camera rig: same absolute clip as
                        // the old app-side camera path. Display rig:
                        // ZDP-anchored clip (near = ez - vH, far = ez +
                        // 1000·vH; ez = rig-local z of the view pose).
                        const float rigVH =
                            g_input.viewParams.virtualDisplayHeight / g_input.viewParams.scaleFactor;

                        // Multi-screen M3: per-view placement under routing — the
                        // display's segment rect (window px) scaled into the tile,
                        // edges rounded independently so two segments sharing a
                        // seam share the column.
                        struct ViewPlace {
                            uint32_t tile;
                            int32_t x, y;
                            uint32_t w, h;
                            bool set;
                        };
                        ViewPlace viewPlace[8] = {};
                        if (routedViews && g_windowW > 0 && g_windowH > 0) {
                            const float fx = (float)renderW / (float)g_windowW;
                            const float fy = (float)renderH / (float)g_windowH;
                            for (uint32_t b = 0; b < viewBindings.bindingCountOutput; b++) {
                                const XrViewDisplayBindingDXR &vb = viewBindingStorage[b];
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

                        rendered = true;
                        uint32_t imageIndex;
                        if (AcquireSwapchainImage(xr, imageIndex)) {
                            std::vector<EyeRenderParams> eyeParams(eyeCount);
                            for (int eye = 0; eye < eyeCount; eye++) {
                                const bool placed = routedViews && eye < 8 && viewPlace[eye].set;
                                int vi = eye < (int)viewCount ? eye : 0;
                                XrFovf submitFov = views[vi].fov;
                                if (useRig) {
                                    float nearZ = 0.01f, farZ = 100.0f;
                                    if (!rigCamera) {
                                        float ez = RigLocalEyeZ(rigPose, views[vi].pose.position);
                                        nearZ = (ez - rigVH > 0.001f) ? (ez - rigVH) : 0.001f;
                                        farZ = ez + 1000.0f * rigVH;
                                    }
                                    mat4_view_from_xr_pose(eyeParams[eye].viewMat, views[vi].pose);
                                    // mat4_from_xr_fov is GL-convention; Vulkan clips [0,1].
                                    mat4_from_xr_fov(eyeParams[eye].projMat, views[vi].fov, nearZ, farZ);
                                    convert_projection_gl_to_zero_to_one(eyeParams[eye].projMat);
                                } else {
                                    mat4_view_from_xr_pose(eyeParams[eye].viewMat, views[vi].pose);
                                    mat4_from_xr_fov(eyeParams[eye].projMat, views[vi].fov, 0.01f, 100.0f);
                                }

                                // Tile-aware viewport: place each view in the correct tile position
                                uint32_t tileX = display3D ? (eye % tileColumns) : 0;
                                uint32_t tileY = display3D ? (eye / tileColumns) : 0;
                                uint32_t vpW = renderW;
                                uint32_t vpH = renderH;
                                if (placed) {
                                    tileX = viewPlace[eye].tile % tileColumns;
                                    tileY = viewPlace[eye].tile / tileColumns;
                                }
                                uint32_t vpX = tileX * renderW;
                                uint32_t vpY = tileY * renderH;
                                if (placed) {
                                    // Multi-screen M3: this view's display segment inside its tile.
                                    vpX = (uint32_t)((int32_t)vpX + viewPlace[eye].x);
                                    vpY = (uint32_t)((int32_t)vpY + viewPlace[eye].y);
                                    vpW = viewPlace[eye].w;
                                    vpH = viewPlace[eye].h;
                                }
                                eyeParams[eye].viewportX = vpX;
                                eyeParams[eye].viewportY = vpY;
                                eyeParams[eye].width = vpW;
                                eyeParams[eye].height = vpH;

                                projectionViews[eye].subImage.swapchain = xr.swapchain.swapchain;
                                projectionViews[eye].subImage.imageRect.offset = {(int32_t)vpX, (int32_t)vpY};
                                projectionViews[eye].subImage.imageRect.extent = {(int32_t)vpW, (int32_t)vpH};
                                projectionViews[eye].subImage.imageArrayIndex = 0;
                                projectionViews[eye].pose = views[eye < (int)viewCount ? eye : 0].pose;
                                projectionViews[eye].fov = submitFov;
                            }

                            // ADR-041: fill the inactive tail
                            // [eyeCount, locatedCount). Each keeps its OWN
                            // located pose/fov; only the subimage is aliased
                            // onto view 0's, and the runtime discards it.
                            if (viewCount > 0 && viewCount < locatedCount) {
                                locatedCount = viewCount;
                            }
                            DxrAliasInactiveViews(projectionViews.data(), views.data(),
                                                  locatedCount, (uint32_t)eyeCount);

                            RenderScene(vkRenderer, imageIndex, eyeParams.data(), eyeCount);

                            // 'I' key: snapshot the multi-view atlas via the
                            // runtime-owned XR_DXR_atlas_capture (W6 of #396) —
                            // the runtime does the readback from its own atlas
                            // image, so the app keeps no staging texture.
                            // PROJECTION_ONLY = the app's own projection atlas,
                            // pre-compose. Skipped for mono (1×1) layouts; the
                            // runtime appends "_atlas_<viewCount>_<cols>x<rows>.png".
                            if (g_input.captureAtlasRequested) {
                                g_input.captureAtlasRequested = false;
                                if (xr.pfnCaptureAtlasEXT && xr.session != XR_NULL_HANDLE) {
                                    if (display3D && (tileColumns > 1 || tileRows > 1)) {
                                        std::string prefix = dxr_capture::MakeCaptureAtlasPrefix(
                                            "cube_handle_vk_macos", tileColumns, tileRows);
                                        XrAtlasCaptureInfoDXR info = {XR_TYPE_ATLAS_CAPTURE_INFO_DXR};
                                        info.next = nullptr;
                                        info.stage = XR_ATLAS_CAPTURE_STAGE_PROJECTION_ONLY_DXR;
                                        strncpy(info.pathPrefix, prefix.c_str(),
                                                XR_ATLAS_CAPTURE_PATH_MAX_DXR - 1);
                                        info.pathPrefix[XR_ATLAS_CAPTURE_PATH_MAX_DXR - 1] = '\0';
                                        XrResult cr = xr.pfnCaptureAtlasEXT(xr.session, &info, nullptr);
                                        if (XR_SUCCEEDED(cr)) {
                                            LOG_INFO("Atlas capture requested -> %s_atlas_%u_%ux%u.png",
                                                     prefix.c_str(), tileColumns * tileRows, tileColumns, tileRows);
                                            dxr_capture::TriggerCaptureFlash((__bridge void*)g_metalView);
                                        } else {
                                            LOG_WARN("xrCaptureAtlasDXR failed: 0x%x", (unsigned)cr);
                                        }
                                    } else {
                                        LOG_WARN("Capture skipped: need 3D mode with cols/rows > 1");
                                    }
                                } else {
                                    LOG_WARN("Atlas capture unavailable: XR_DXR_atlas_capture not active");
                                }
                            }
                            ReleaseSwapchainImage(xr);
                        } else {
                            rendered = false;
                        }

                        // #1581 — publish what the quad pass OUGHT to produce,
                        // so the atlas dump can be checked against arithmetic
                        // instead of against a feeling.
                        //
                        // Quad (A) is axis-aligned with the eye and lives in
                        // LOCAL — the same space the projection layer's view
                        // poses are submitted in — so its projected width is
                        // exactly
                        //     px = size_m * tile_w_px / ((tan(fovR) - tan(fovL)) * d)
                        // where d is the eye-to-quad distance along the eye's
                        // -Z. Everything on the right-hand side is read from
                        // what the runtime just handed us at xrLocateViews;
                        // nothing is assumed about the compositor's camera. A
                        // compositor using the old hardcoded +-45 deg camera
                        // misses this by 1.7-2.7x, which is the whole point.
                        if (g_quadTest && g_quadActive && viewCount >= 1 && g_renderW > 0) {
                            static int quadExpectLogged = 0;
                            if (g_frameCount > 60 && quadExpectLogged < 2) {
                                quadExpectLogged++;
                                const float cw = (g_input.canvasWidthM > 0.01f)
                                                     ? g_input.canvasWidthM : 0.44f;
                                const float ch = (g_input.canvasHeightM > 0.01f)
                                                     ? g_input.canvasHeightM : 0.24f;
                                const float sizeA = kQuadFracA * ch;
                                const XrVector3f qa = {kQuadAx * cw, kQuadAy * ch, kQuadAz * ch};

                                LOG_INFO("[QUAD-EXPECT] canvas=%.4fx%.4f m  quadA size=%.4f m at LOCAL "
                                         "(%.4f,%.4f,%.4f)",
                                         cw, ch, sizeA, qa.x, qa.y, qa.z);

                                for (uint32_t v = 0; v < viewCount && v < 8; v++) {
                                    const XrPosef& e = views[v].pose;
                                    XrQuaternionf inv = {-e.orientation.x, -e.orientation.y,
                                                         -e.orientation.z, e.orientation.w};
                                    float lx, ly, lz;
                                    quat_rotate_vec3(inv, qa.x - e.position.x, qa.y - e.position.y,
                                                     qa.z - e.position.z, &lx, &ly, &lz);
                                    const float dEye = -lz;
                                    const float tanL = tanf(views[v].fov.angleLeft);
                                    const float tanR = tanf(views[v].fov.angleRight);
                                    const float tanSpanX = tanR - tanL;
                                    const float expectPx =
                                        (dEye > 0.001f && tanSpanX > 0.0001f)
                                            ? (sizeA * (float)g_renderW / (tanSpanX * dEye))
                                            : 0.0f;
                                    // Tile-local x and y of the quad CENTRE, same
                                    // derivation. y matters as much as x: the
                                    // vertical mapping is where a Vulkan-vs-GL
                                    // clip-Y convention slip hides, and an
                                    // asymmetric Kooima fov turns that slip into a
                                    // large displacement rather than a no-op.
                                    const float tanU = tanf(views[v].fov.angleUp);
                                    const float tanD = tanf(views[v].fov.angleDown);
                                    const float tanSpanY = tanU - tanD;
                                    const float centrePx =
                                        (dEye > 0.001f && tanSpanX > 0.0001f)
                                            ? ((lx / dEye) - tanL) / tanSpanX * (float)g_renderW
                                            : 0.0f;
                                    const float centrePy =
                                        (dEye > 0.001f && tanSpanY > 0.0001f)
                                            ? (tanU - (ly / dEye)) / tanSpanY * (float)g_renderH
                                            : 0.0f;
                                    LOG_INFO("[QUAD-EXPECT] view=%u tile=%ux%u fovLRUD=(%.4f,%.4f,%.4f,%.4f) rad "
                                             "eye=(%.4f,%.4f,%.4f) quadA_eyerel=(%.4f,%.4f,%.4f) d=%.4f m "
                                             "tanSpanX=%.4f -> width %.1f px (%.1f%% of tile), centre (%.1f, %.1f) px",
                                             v, g_renderW, g_renderH, views[v].fov.angleLeft,
                                             views[v].fov.angleRight, views[v].fov.angleUp,
                                             views[v].fov.angleDown, e.position.x, e.position.y,
                                             e.position.z, lx, ly, lz, dEye, tanSpanX, expectPx,
                                             100.0f * expectPx / (float)g_renderW, centrePx, centrePy);
                                }
                            }
                        }
                    }
                }

                // Render HUD into the window-space layer swapchain (when visible).
                // INV-4.10: re-render + upload only when the HUD text changed.
                // Otherwise the layer keeps showing the swapchain's last
                // released image (OpenXR composes the most recently released
                // one), so an unchanged HUD costs no acquire, no upload and no
                // blocking submit.
                bool hudSubmitted = false;
                if (hudReady && g_input.hudVisible && rendered && frameState.shouldRender) {
                    static std::wstring s_hudUploadedKey;
                    static bool s_hudHasImage = false;
                    std::wstring hudKey = g_hudSessionText + L'\x1f' + g_hudModeText + L'\x1f' +
                        g_hudPerfText + L'\x1f' + g_hudDisplayText + L'\x1f' + g_hudEyeText +
                        L'\x1f' + g_hudCameraText + L'\x1f' + g_hudStereoText + L'\x1f' +
                        g_hudHelpText;
                    uint32_t hudIndex = 0;
                    if (s_hudHasImage && hudKey == s_hudUploadedKey) {
                        hudSubmitted = true;
                    } else if (AcquireHudSwapchainImage(hudSwapchain, hudIndex)) {
                        uint32_t rowPitch = 0;
                        const void* pixels = RenderHudAndMap(hudRenderer, &rowPitch,
                            g_hudSessionText, g_hudModeText, g_hudPerfText, g_hudDisplayText,
                            g_hudEyeText, g_hudCameraText, g_hudStereoText, g_hudHelpText);
                        if (pixels) {
                            if (UploadHudPixels(hudUploader, hudVkImages[hudIndex], pixels, rowPitch)) {
                                hudSubmitted = true;
                                s_hudHasImage = true;
                                s_hudUploadedKey = std::move(hudKey);
                            }
                            UnmapHud(hudRenderer);
                        }
                        ReleaseHudSwapchainImage(hudSwapchain);
                    }
                }

                if (rendered && hudSubmitted) {
                    float hudAR = (float)HUD_PIXEL_WIDTH / (float)HUD_PIXEL_HEIGHT;
                    float windowAR = (g_windowW > 0 && g_windowH > 0)
                        ? (float)g_windowW / (float)g_windowH : 1.0f;
                    float fracW = HUD_WIDTH_FRACTION;
                    float fracH = fracW * windowAR / hudAR;
                    if (fracH > 1.0f) { fracH = 1.0f; fracW = hudAR / windowAR; }
                    SubmitWindowSpaceHudFrame(
                        xr.session, xr.localSpace, frameState.predictedDisplayTime,
                        XR_ENVIRONMENT_BLEND_MODE_OPAQUE,
                        projectionViews.data(), locatedCount,
                        hudSwapchain, 0.0f, 0.0f, fracW, fracH, 0.0f);
                } else if (rendered) {
                    // #1581: identical projection layer, plus the three quads.
                    if (g_quadTest && g_quadActive && g_quadSwapchain != XR_NULL_HANDLE) {
                        EndFrameWithQuads(xr, frameState.predictedDisplayTime,
                                          projectionViews.data(), locatedCount);
                    } else {
                        EndFrame(xr, frameState.predictedDisplayTime, projectionViews.data(), locatedCount);
                    }
                } else {
                    XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
                    endInfo.displayTime = frameState.predictedDisplayTime;
                    endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                    endInfo.layerCount = 0;
                    endInfo.layers = nullptr;
                    xrEndFrame(xr.session, &endInfo);
                }
            }
        } else {
            usleep(100000);
        }

        // Refresh cached HUD section strings (consumed each frame by RenderHudAndMap).
        g_hudUpdateTimer += deltaTime;
        if (g_hudUpdateTimer >= 0.5f) {
            g_hudUpdateTimer = 0.0f;

            auto utf8ToW = [](const char* s) -> std::wstring {
                NSString* ns = [NSString stringWithUTF8String:(s ? s : "")];
                NSData* d = [ns dataUsingEncoding:NSUTF32LittleEndianStringEncoding];
                size_t n = d.length / sizeof(wchar_t);
                std::wstring w(n, L'\0');
                if (n) memcpy((void*)w.data(), d.bytes, d.length);
                return w;
            };

            const char *sessionStateNames[] = {
                "UNKNOWN", "IDLE", "READY", "SYNCHRONIZED",
                "VISIBLE", "FOCUSED", "STOPPING", "LOSS_PENDING", "EXITING"};
            int stateIdx = (int)xr.sessionState;
            const char *sessionStateName = (stateIdx >= 0 && stateIdx < 9)
                ? sessionStateNames[stateIdx] : "INVALID";

            char buf[512];
            snprintf(buf, sizeof(buf), "%s\nSession: %s",
                xr.systemName, sessionStateName);
            g_hudSessionText = utf8ToW(buf);

            const char *outputModeName = (xr.currentModeIndex < xr.renderingModeCount)
                ? xr.renderingModeNames[xr.currentModeIndex] : "?";
            bool display3D = (xr.currentModeIndex < xr.renderingModeCount)
                ? xr.renderingModeDisplay3D[xr.currentModeIndex] : true;
            bool isReq = (xr.currentModeIndex < xr.renderingModeCount)
                ? xr.renderingModeIsRequestable[xr.currentModeIndex] : true;
            const char *lockSuffix = isReq ? "" : " [locked by workspace]";
            const char *kooimaMode = g_input.cameraMode
                ? "Camera-Centric [C=Toggle]" : "Display-Centric [C=Toggle]";
            snprintf(buf, sizeof(buf),
                "XR_DXR_cocoa_window_binding: %s (Vulkan)\nMode: %s (%s)%s\nKooima: %s",
                xr.hasCocoaWindowBinding ? "ACTIVE" : "NOT AVAILABLE",
                outputModeName, display3D ? "3D" : "2D", lockSuffix, kooimaMode);
            g_hudModeText = utf8ToW(buf);

            double fps = (g_avgFrameTime > 0) ? 1.0 / g_avgFrameTime : 0;
            snprintf(buf, sizeof(buf), "FPS: %.0f  (%.1f ms)\nRender: %ux%u  Window: %ux%u",
                fps, g_avgFrameTime * 1000.0,
                g_renderW, g_renderH, g_windowW, g_windowH);
            g_hudPerfText = utf8ToW(buf);

            snprintf(buf, sizeof(buf),
                "Display: %.3f x %.3f m\nScale: %.2f x %.2f\nNominal: (%.3f, %.3f, %.3f)",
                xr.displayWidthM, xr.displayHeightM,
                xr.recommendedViewScaleX, xr.recommendedViewScaleY,
                xr.nominalViewerX, xr.nominalViewerY, xr.nominalViewerZ);
            g_hudDisplayText = utf8ToW(buf);

            std::string eyeLines;
            for (uint32_t e = 0; e < xr.eyeCount && e < 8; e++) {
                char line[128];
                snprintf(line, sizeof(line), "Eye[%u]: (%.3f, %.3f, %.3f)\n",
                    e, xr.eyePositions[e][0], xr.eyePositions[e][1], xr.eyePositions[e][2]);
                eyeLines += line;
            }
            const char *eyeModeName = (xr.activeEyeTrackingMode == 1) ? "MANUAL" : "MANAGED";
            char eyeTrackLine[80];
            snprintf(eyeTrackLine, sizeof(eyeTrackLine), "Tracking: %s [%s] [T]",
                xr.isEyeTracking ? "YES" : "NO", eyeModeName);
            eyeLines += eyeTrackLine;
            g_hudEyeText = utf8ToW(eyeLines.c_str());

            const char *poseLabel = g_input.cameraMode ? "Virtual Camera" : "Virtual Display";
            snprintf(buf, sizeof(buf), "%s: (%.2f, %.2f, %.2f)",
                poseLabel, g_input.cameraPosX, g_input.cameraPosY, g_input.cameraPosZ);
            g_hudCameraText = utf8ToW(buf);

            const char *param1Label = g_input.cameraMode ? "Conv" : "Persp";
            const char *param2Label = g_input.cameraMode ? "Zoom" : "Scale";
            float param1Val = g_input.cameraMode
                ? g_input.viewParams.invConvergenceDistance : g_input.viewParams.perspectiveFactor;
            float param2Val = g_input.cameraMode
                ? g_input.viewParams.zoomFactor : g_input.viewParams.scaleFactor;
            char valueLine[96];
            if (g_input.cameraMode) {
                float tanHFOV = CAMERA_HALF_TAN_VFOV / g_input.viewParams.zoomFactor;
                snprintf(valueLine, sizeof(valueLine), "tanHFOV: %.3f", tanHFOV);
            } else {
                float m2v = (g_input.viewParams.virtualDisplayHeight > 0.0f && xr.displayHeightM > 0.0f)
                    ? g_input.viewParams.virtualDisplayHeight / xr.displayHeightM : 1.0f;
                snprintf(valueLine, sizeof(valueLine), "vHeight: %.3f  m2v: %.3f",
                    g_input.viewParams.virtualDisplayHeight, m2v);
            }
            snprintf(buf, sizeof(buf), "IPD: %.2f  Parallax: %.2f\n%s: %.2f  %s: %.2f\n%s",
                g_input.viewParams.ipdFactor, g_input.viewParams.parallaxFactor,
                param1Label, param1Val, param2Label, param2Val, valueLine);
            g_hudStereoText = utf8ToW(buf);

            const char *scrollHint = g_input.cameraMode ? "Scroll=Zoom" : "Scroll=Scale";
            const char *perspHint = g_input.cameraMode ? "Opt=Conv" : "Opt=Persp";
            char outputHint[32] = "";
            if (xr.renderingModeCount > 1) {
                snprintf(outputHint, sizeof(outputHint), "  0-%u=Mode", xr.renderingModeCount - 1);
            }
            snprintf(buf, sizeof(buf),
                "WASD/QE=Move  Drag=Look  Space=Reset\n"
                "%s  Shift=IPD  Ctrl=Parallax  %s\n"
                "V=Mode%s  T=EyeMode  Shift+Tab=HUD  ESC=Quit",
                scrollHint, perspHint, outputHint);
            g_hudHelpText = utf8ToW(buf);
        }
    }

    // Clean exit
    if (!xr.exitRequested && xr.session != XR_NULL_HANDLE && xr.sessionRunning) {
        LOG_INFO("Requesting session exit...");
        xrRequestExitSession(xr.session);
        for (int i = 0; i < 100 && !xr.exitRequested; i++) {
            PollEvents(xr);
            usleep(10000);
        }
    }

    LOG_INFO("=== Shutting down ===");

    if (hudReady) {
        // HUD uploader submits through vkRenderer.ring — clean up before
        // CleanupVkRenderer destroys it.
        CleanupHudVkUploader(hudUploader);
        CleanupHudRenderer(hudRenderer);
    }
    if (hudSwapchain.swapchain != XR_NULL_HANDLE) {
        // Destroy before CleanupOpenXR releases the session.
        xrDestroySwapchain(hudSwapchain.swapchain);
    }
    if (g_quadSwapchain != XR_NULL_HANDLE) { // #1581
        xrDestroySwapchain(g_quadSwapchain);
        g_quadSwapchain = XR_NULL_HANDLE;
    }

    CleanupVkRenderer(vkRenderer);
    CleanupOpenXR(xr);
    vkDestroyDevice(vkDevice, nullptr);
    vkDestroyInstance(vkInstance, nullptr);

    LOG_INFO("Application shutdown complete");
    return 0;
}
