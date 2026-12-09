// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Metal OpenXR spinning cube with external window (cocoa_window_binding)
 *
 * Demonstrates XR_DXR_cocoa_window_binding with Metal: the app creates its own
 * NSWindow + CAMetalLayer-backed NSView and passes the NSView to the runtime.
 * The runtime renders into the app's window instead of creating its own.
 *
 * Features:
 * - App creates and owns the NSWindow (XR_DXR_cocoa_window_binding)
 * - Mouse drag camera rotation, scroll zoom, WASD movement
 * - Metal rendering (no Vulkan/MoltenVK dependency)
 * - ESC to quit, Space to reset view
 */

#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>

#define XR_USE_GRAPHICS_API_METAL
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/XR_DXR_cocoa_window_binding.h>

#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <strings.h> // strcasecmp
#include <string>
#include <chrono>
#include <utility>
#include <vector>

#include <unistd.h>
#include <mach-o/dyld.h>

// stb_image implementation TU lives in displayxr::common (stb_image_impl_macos.cpp) — declarations only here (#396 W4).
#include "stb_image.h"
#include "view_params.h"
#include "mode_switch.h" // dxr::ModeSwitch — smooth 2D<->3D disparity ramp (step() per frame)
#include "mode_switch_test_knob.h" // DXR_TEST_MODE_TOGGLE_S scripted toggles + ramp trace
#include "rig_mode.h"
#include "atlas_capture.h"
#include "xr_window_space_hud.h"
#include "hud_renderer_macos.h"
#include <openxr/XR_DXR_display_info.h>
#include <openxr/XR_DXR_local_3d_zone.h>
#include <openxr/XR_DXR_atlas_capture.h>
#include <openxr/XR_DXR_mcp_tools.h>
#include <openxr/XR_DXR_view_rig.h>
#include <openxr/XR_DXR_cursor_depth.h>
#include "dxr_view_config.h" // #1486 PRIMARY_MULTIVIEW_DXR opt-in
#include "dxr_worst_case.h"  // INV-4.2: size the swapchain once at the stated worst case
#include "cursor_depth.h"    // dxr::CursorDepth — XR_DXR_cursor_depth bookkeeping (ADR-046)
#include "stereo_photo_test.h" // XR_DXR_cursor_depth v7 test content (ADR-046 Amendment 3)
#include "dxr_stylus.h"       // --stylus: the shared OpenXR half (ADR-034 Amendment 8)
#include "tracking_loss_director.h" // T/L: MANUAL eye-tracking demo (director + status bar)
#include "dxr_mode_tracking.h" // does the ACTIVE rendering mode track the viewer?
#include "bar_label_font.h"          // the status bar's text label (5x7 bitmap font as rects)

// ============================================================================
// Logging
// ============================================================================

#define LOG_INFO(fmt, ...) fprintf(stderr, "[INFO] " fmt "\n", ##__VA_ARGS__)
#define LOG_WARN(fmt, ...) fprintf(stderr, "[WARN] " fmt "\n", ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...) fprintf(stderr, "[ERROR] " fmt "\n", ##__VA_ARGS__)

#define XR_CHECK(call)                                                         \
    do {                                                                       \
        XrResult _r = (call);                                                  \
        if (XR_FAILED(_r)) {                                                   \
            LOG_ERROR("OpenXR error %d at %s:%d", _r, __FILE__, __LINE__);     \
            return false;                                                      \
        }                                                                      \
    } while (0)

// ============================================================================
// XR_DXR_mcp_tools — reference adoption (#447)
//
// This is the canonical in-tree example of an app exposing its own MCP
// tools to agents: declare an appId matching the manifest `id` (the
// agent-visible tool prefix, e.g. cube-metal__set_spin through the
// workspace aggregator), register tools after session create, and
// answer XrEventDataMCPToolCallDXR from the normal event pump. Inert
// when the MCP capability is disabled. Spec:
// docs/specs/extensions/XR_DXR_mcp_tools.md.
// ============================================================================

static bool g_hasMcpToolsExt = false;
static PFN_xrSetMCPAppInfoDXR g_pfnSetMCPAppInfo = nullptr;
static PFN_xrRegisterMCPToolDXR g_pfnRegisterMCPTool = nullptr;
static PFN_xrGetMCPToolCallArgsDXR g_pfnGetMCPToolCallArgs = nullptr;
static PFN_xrSubmitMCPToolResultDXR g_pfnSubmitMCPToolResult = nullptr;

//! Cube spin speed in rad/s — historically hardcoded 0.5; now agent-settable.
static float g_spinSpeed = 0.5f;

// ============================================================================
// Math (column-major 4x4 matrices)
// ============================================================================

static void mat4_identity(float m[16])
{
    memset(m, 0, 16 * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

static void mat4_multiply(float out[16], const float a[16], const float b[16])
{
    float tmp[16];
    for (int c = 0; c < 4; c++) {
        for (int r = 0; r < 4; r++) {
            tmp[c * 4 + r] = 0;
            for (int k = 0; k < 4; k++)
                tmp[c * 4 + r] += a[k * 4 + r] * b[c * 4 + k];
        }
    }
    memcpy(out, tmp, sizeof(tmp));
}

static void mat4_translation(float m[16], float x, float y, float z)
{
    mat4_identity(m);
    m[12] = x; m[13] = y; m[14] = z;
}

static void mat4_scaling(float m[16], float s)
{
    mat4_identity(m);
    m[0] = m[5] = m[10] = s;
}

static void mat4_rotation_y(float m[16], float angle)
{
    mat4_identity(m);
    float c = cosf(angle), s = sinf(angle);
    m[0] = c; m[2] = -s;
    m[8] = s; m[10] = c;
}

static void mat4_from_xr_fov(float m[16], const XrFovf &fov, float nearZ, float farZ)
{
    float l = tanf(fov.angleLeft);
    float r = tanf(fov.angleRight);
    float u = tanf(fov.angleUp);
    float d = tanf(fov.angleDown);

    float w = r - l;
    float h = u - d;

    memset(m, 0, 16 * sizeof(float));
    m[0]  = 2.0f / w;
    m[5]  = 2.0f / h;
    m[8]  = (r + l) / w;
    m[9]  = (u + d) / h;
    // Metal uses z range [0, 1] (not OpenGL's [-1, 1])
    m[10] = -farZ / (farZ - nearZ);
    m[11] = -1.0f;
    m[14] = -(farZ * nearZ) / (farZ - nearZ);
}

static void mat4_view_from_xr_pose(float m[16], const XrPosef &pose)
{
    float x = pose.orientation.x, y = pose.orientation.y;
    float z = pose.orientation.z, w = pose.orientation.w;

    float r00 = 1 - 2*(y*y + z*z), r01 = 2*(x*y + w*z),     r02 = 2*(x*z - w*y);
    float r10 = 2*(x*y - w*z),     r11 = 1 - 2*(x*x + z*z), r12 = 2*(y*z + w*x);
    float r20 = 2*(x*z + w*y),     r21 = 2*(y*z - w*x),      r22 = 1 - 2*(x*x + y*y);

    float px = pose.position.x, py = pose.position.y, pz = pose.position.z;

    mat4_identity(m);
    m[0] = r00; m[1] = r10; m[2]  = r20;
    m[4] = r01; m[5] = r11; m[6]  = r21;
    m[8] = r02; m[9] = r12; m[10] = r22;
    m[12] = -(r00*px + r01*py + r02*pz);
    m[13] = -(r10*px + r11*py + r12*pz);
    m[14] = -(r20*px + r21*py + r22*pz);
}

// Model matrix (R | t) from an XrPosef — the forward transform, unlike
// mat4_view_from_xr_pose's inverse. Used for controller markers (#823).
static void mat4_model_from_xr_pose(float m[16], const XrPosef &pose)
{
    float x = pose.orientation.x, y = pose.orientation.y;
    float z = pose.orientation.z, w = pose.orientation.w;

    mat4_identity(m);
    m[0] = 1 - 2*(y*y + z*z); m[1] = 2*(x*y + w*z);     m[2]  = 2*(x*z - w*y);
    m[4] = 2*(x*y - w*z);     m[5] = 1 - 2*(x*x + z*z); m[6]  = 2*(y*z + w*x);
    m[8] = 2*(x*z + w*y);     m[9] = 2*(y*z - w*x);     m[10] = 1 - 2*(x*x + y*y);
    m[12] = pose.position.x;
    m[13] = pose.position.y;
    m[14] = pose.position.z;
}

// ============================================================================
// Hands mode (#825 Tier 2) — optional, `--hands` / DXR_HANDS=1.
//
// XR_EXT_hand_tracking consumer (port of cube_handle_d3d11_win's): creates a
// hand tracker per hand, locates all 26 joints at display time every frame,
// and renders each tracked joint as a tiny marker cube. Drive it with any
// hand-tracking input provider — sim_input (scripted curl wave,
// hardware-free), ultraleap, or a camera hand tracker. Composes with
// --actions (grip markers + joint markers together).
// ============================================================================

static bool g_hasHandTrackingExt = false;
static bool g_handsMode = false;

struct HandsState {
    PFN_xrCreateHandTrackerEXT pfnCreate = nullptr;
    PFN_xrDestroyHandTrackerEXT pfnDestroy = nullptr;
    PFN_xrLocateHandJointsEXT pfnLocate = nullptr;
    XrHandTrackerEXT tracker[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE}; // 0 = left, 1 = right

    // Per-frame results consumed by the renderer.
    bool active[2] = {false, false};
    XrHandJointLocationEXT joints[2][XR_HAND_JOINT_COUNT_EXT];
    uint64_t locateCount = 0;
};
static HandsState g_hands;

static bool SetupHands(XrInstance instance, XrSystemId systemId, XrSession session)
{
    if (!g_hasHandTrackingExt) {
        LOG_ERROR("hands: XR_EXT_hand_tracking not available on this runtime");
        return false;
    }

    // The runtime only supports hand tracking when a hand-tracking-capable
    // input provider claimed the roles — surface that verdict up front.
    XrSystemHandTrackingPropertiesEXT htProps = {XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
    XrSystemProperties sysProps = {XR_TYPE_SYSTEM_PROPERTIES, &htProps};
    if (XR_SUCCEEDED(xrGetSystemProperties(instance, systemId, &sysProps))) {
        LOG_INFO("hands: XrSystemHandTrackingPropertiesEXT.supportsHandTracking = %d",
                 htProps.supportsHandTracking);
        if (!htProps.supportsHandTracking) {
            LOG_ERROR("hands: system reports no hand tracking (no provider with hand-tracking "
                      "devices registered?)");
            return false;
        }
    }

    if (XR_FAILED(xrGetInstanceProcAddr(instance, "xrCreateHandTrackerEXT",
                                        (PFN_xrVoidFunction *)&g_hands.pfnCreate)) ||
        XR_FAILED(xrGetInstanceProcAddr(instance, "xrDestroyHandTrackerEXT",
                                        (PFN_xrVoidFunction *)&g_hands.pfnDestroy)) ||
        XR_FAILED(xrGetInstanceProcAddr(instance, "xrLocateHandJointsEXT",
                                        (PFN_xrVoidFunction *)&g_hands.pfnLocate))) {
        LOG_ERROR("hands: xrGetInstanceProcAddr for XR_EXT_hand_tracking functions failed");
        return false;
    }

    for (int hand = 0; hand < 2; hand++) {
        XrHandTrackerCreateInfoEXT ci = {XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
        ci.hand = hand == 0 ? XR_HAND_LEFT_EXT : XR_HAND_RIGHT_EXT;
        ci.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
        XrResult cr = g_hands.pfnCreate(session, &ci, &g_hands.tracker[hand]);
        if (XR_FAILED(cr)) {
            LOG_ERROR("hands: xrCreateHandTrackerEXT (hand %d) failed: %d", hand, cr);
            return false;
        }
    }

    LOG_INFO("hands: hand trackers created (default joint set, %d joints)", XR_HAND_JOINT_COUNT_EXT);
    return true;
}

//! Per-frame: locate all joints of both hands at display time.
static void UpdateHands(XrSpace baseSpace, XrTime displayTime)
{
    for (int hand = 0; hand < 2; hand++) {
        g_hands.active[hand] = false;
        if (g_hands.tracker[hand] == XR_NULL_HANDLE) {
            continue;
        }

        XrHandJointsLocateInfoEXT li = {XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
        li.baseSpace = baseSpace;
        li.time = displayTime;

        XrHandJointLocationsEXT locations = {XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
        locations.jointCount = XR_HAND_JOINT_COUNT_EXT;
        locations.jointLocations = g_hands.joints[hand];

        if (XR_FAILED(g_hands.pfnLocate(g_hands.tracker[hand], &li, &locations))) {
            continue;
        }
        g_hands.active[hand] = locations.isActive == XR_TRUE;
    }
    g_hands.locateCount++;

    // Throttled progress line (~every 2 s at 60 FPS) for headless-log runs.
    if (g_hands.locateCount % 120 == 1) {
        const XrHandJointLocationEXT &lw = g_hands.joints[0][XR_HAND_JOINT_WRIST_EXT];
        const XrHandJointLocationEXT &rw = g_hands.joints[1][XR_HAND_JOINT_WRIST_EXT];
        LOG_INFO("hands: locate #%llu L(active=%d wrist %.2f,%.2f,%.2f) R(active=%d wrist %.2f,%.2f,%.2f)",
                 (unsigned long long)g_hands.locateCount, g_hands.active[0], lw.pose.position.x,
                 lw.pose.position.y, lw.pose.position.z, g_hands.active[1], rw.pose.position.x,
                 rw.pose.position.y, rw.pose.position.z);
    }
}

static void CleanupHands()
{
    for (int hand = 0; hand < 2; hand++) {
        if (g_hands.tracker[hand] != XR_NULL_HANDLE && g_hands.pfnDestroy != nullptr) {
            g_hands.pfnDestroy(g_hands.tracker[hand]);
            g_hands.tracker[hand] = XR_NULL_HANDLE;
        }
    }
}

// ============================================================================
// Actions mode (#823 Phase 3) — optional, `--actions` / DXR_ACTIONS=1.
//
// First in-repo consumer of the OpenXR action system: an action set with a
// pose + select + haptic action on khr/simple_controller, synced every
// frame; tracked controllers render as small marker cubes (bigger while
// select is pressed), and a select press fires xrApplyHapticFeedback.
// Drive the controllers with the sim_input provider (deterministic
// circles) or net_input + scripts/net_input_feeder.py.
// ============================================================================

static bool g_actionsMode = false;
// Stylus mode (`--stylus`, below): declared here because --actions defers its attach to it.
static bool g_stylusMode = false;

struct ActionsState {
    XrActionSet actionSet = XR_NULL_HANDLE;
    XrAction poseAction = XR_NULL_HANDLE;
    XrAction selectAction = XR_NULL_HANDLE;
    XrAction hapticAction = XR_NULL_HANDLE;
    XrPath handPaths[2] = {XR_NULL_PATH, XR_NULL_PATH}; // 0 = left, 1 = right
    XrSpace gripSpaces[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};

    // Per-frame results consumed by the renderer.
    bool poseValid[2] = {false, false};
    XrPosef pose[2];
    bool selectPressed[2] = {false, false};
    bool prevSelectPressed[2] = {false, false};
    uint64_t syncCount = 0;
    uint64_t hapticsFired = 0;
};
static ActionsState g_actions;

static bool CreateActionsSpaces(XrSession session);

static bool SetupActions(XrInstance instance, XrSession session)
{
    XrActionSetCreateInfo setInfo = {XR_TYPE_ACTION_SET_CREATE_INFO};
    strncpy(setInfo.actionSetName, "cube_actions", sizeof(setInfo.actionSetName) - 1);
    strncpy(setInfo.localizedActionSetName, "Cube Actions", sizeof(setInfo.localizedActionSetName) - 1);
    if (XR_FAILED(xrCreateActionSet(instance, &setInfo, &g_actions.actionSet))) {
        LOG_ERROR("actions: xrCreateActionSet failed");
        return false;
    }

    xrStringToPath(instance, "/user/hand/left", &g_actions.handPaths[0]);
    xrStringToPath(instance, "/user/hand/right", &g_actions.handPaths[1]);

    XrActionCreateInfo ai = {XR_TYPE_ACTION_CREATE_INFO};
    ai.countSubactionPaths = 2;
    ai.subactionPaths = g_actions.handPaths;

    ai.actionType = XR_ACTION_TYPE_POSE_INPUT;
    strncpy(ai.actionName, "hand_pose", sizeof(ai.actionName) - 1);
    strncpy(ai.localizedActionName, "Hand Pose", sizeof(ai.localizedActionName) - 1);
    if (XR_FAILED(xrCreateAction(g_actions.actionSet, &ai, &g_actions.poseAction))) {
        LOG_ERROR("actions: create pose action failed");
        return false;
    }

    ai.actionType = XR_ACTION_TYPE_BOOLEAN_INPUT;
    strncpy(ai.actionName, "select", sizeof(ai.actionName) - 1);
    strncpy(ai.localizedActionName, "Select", sizeof(ai.localizedActionName) - 1);
    if (XR_FAILED(xrCreateAction(g_actions.actionSet, &ai, &g_actions.selectAction))) {
        LOG_ERROR("actions: create select action failed");
        return false;
    }

    ai.actionType = XR_ACTION_TYPE_VIBRATION_OUTPUT;
    strncpy(ai.actionName, "haptic", sizeof(ai.actionName) - 1);
    strncpy(ai.localizedActionName, "Haptic", sizeof(ai.localizedActionName) - 1);
    if (XR_FAILED(xrCreateAction(g_actions.actionSet, &ai, &g_actions.hapticAction))) {
        LOG_ERROR("actions: create haptic action failed");
        return false;
    }

    // khr/simple_controller bindings for both hands.
    XrPath profile;
    xrStringToPath(instance, "/interaction_profiles/khr/simple_controller", &profile);
    XrPath gripL, gripR, selectL, selectR, hapticL, hapticR;
    xrStringToPath(instance, "/user/hand/left/input/grip/pose", &gripL);
    xrStringToPath(instance, "/user/hand/right/input/grip/pose", &gripR);
    xrStringToPath(instance, "/user/hand/left/input/select/click", &selectL);
    xrStringToPath(instance, "/user/hand/right/input/select/click", &selectR);
    xrStringToPath(instance, "/user/hand/left/output/haptic", &hapticL);
    xrStringToPath(instance, "/user/hand/right/output/haptic", &hapticR);

    XrActionSuggestedBinding bindings[6] = {
        {g_actions.poseAction, gripL},   {g_actions.poseAction, gripR},
        {g_actions.selectAction, selectL}, {g_actions.selectAction, selectR},
        {g_actions.hapticAction, hapticL}, {g_actions.hapticAction, hapticR},
    };
    XrInteractionProfileSuggestedBinding suggest = {XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    suggest.interactionProfile = profile;
    suggest.suggestedBindings = bindings;
    suggest.countSuggestedBindings = 6;
    if (XR_FAILED(xrSuggestInteractionProfileBindings(instance, &suggest))) {
        LOG_ERROR("actions: suggest bindings failed");
        return false;
    }

    if (g_stylusMode) {
        // One attach per session: --stylus attaches this set together with its
        // own and then creates these spaces (CreateActionsSpaces).
        LOG_INFO("actions: bindings suggested; attach deferred to --stylus");
        return true;
    }

    XrSessionActionSetsAttachInfo attach = {XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
    attach.countActionSets = 1;
    attach.actionSets = &g_actions.actionSet;
    if (XR_FAILED(xrAttachSessionActionSets(session, &attach))) {
        LOG_ERROR("actions: xrAttachSessionActionSets failed");
        return false;
    }
    if (!CreateActionsSpaces(session)) {
        return false;
    }

    LOG_INFO("actions: action set attached (khr/simple_controller, pose + select + haptic)");
    return true;
}

static bool CreateActionsSpaces(XrSession session)
{
    for (int hand = 0; hand < 2; hand++) {
        XrActionSpaceCreateInfo si = {XR_TYPE_ACTION_SPACE_CREATE_INFO};
        si.action = g_actions.poseAction;
        si.subactionPath = g_actions.handPaths[hand];
        si.poseInActionSpace.orientation.w = 1.0f;
        if (XR_FAILED(xrCreateActionSpace(session, &si, &g_actions.gripSpaces[hand]))) {
            LOG_ERROR("actions: create action space (hand %d) failed", hand);
            return false;
        }
    }
    return true;
}

//! Per-frame: sync + read state + locate the grip spaces at display time.
static void UpdateActions(XrSession session, XrSpace baseSpace, XrTime displayTime)
{
    XrActiveActionSet active = {g_actions.actionSet, XR_NULL_PATH};
    XrActionsSyncInfo syncInfo = {XR_TYPE_ACTIONS_SYNC_INFO};
    syncInfo.countActiveActionSets = 1;
    syncInfo.activeActionSets = &active;
    XrResult sr = xrSyncActions(session, &syncInfo);
    if (sr == XR_SESSION_NOT_FOCUSED) {
        // Normal until the session reaches FOCUSED; markers stay hidden.
        g_actions.poseValid[0] = g_actions.poseValid[1] = false;
        return;
    }
    if (XR_FAILED(sr)) {
        return;
    }
    g_actions.syncCount++;

    for (int hand = 0; hand < 2; hand++) {
        g_actions.prevSelectPressed[hand] = g_actions.selectPressed[hand];
        g_actions.poseValid[hand] = false;
        g_actions.selectPressed[hand] = false;

        XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
        gi.subactionPath = g_actions.handPaths[hand];

        gi.action = g_actions.poseAction;
        XrActionStatePose poseState = {XR_TYPE_ACTION_STATE_POSE};
        if (XR_FAILED(xrGetActionStatePose(session, &gi, &poseState)) || !poseState.isActive) {
            continue;
        }

        XrSpaceLocation loc = {XR_TYPE_SPACE_LOCATION};
        if (XR_FAILED(xrLocateSpace(g_actions.gripSpaces[hand], baseSpace, displayTime, &loc))) {
            continue;
        }
        const XrSpaceLocationFlags needed =
            XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
        if ((loc.locationFlags & needed) != needed) {
            continue;
        }
        g_actions.poseValid[hand] = true;
        g_actions.pose[hand] = loc.pose;

        gi.action = g_actions.selectAction;
        XrActionStateBoolean sel = {XR_TYPE_ACTION_STATE_BOOLEAN};
        if (XR_SUCCEEDED(xrGetActionStateBoolean(session, &gi, &sel)) && sel.isActive) {
            g_actions.selectPressed[hand] = sel.currentState == XR_TRUE;
        }

        // Rising edge → haptic pulse on that hand (full round-trip:
        // xrApplyHapticFeedback → set_output → provider).
        if (g_actions.selectPressed[hand] && !g_actions.prevSelectPressed[hand]) {
            XrHapticVibration vib = {XR_TYPE_HAPTIC_VIBRATION};
            vib.amplitude = 0.8f;
            vib.frequency = XR_FREQUENCY_UNSPECIFIED;
            vib.duration = 100 * 1000 * 1000; // 100 ms
            XrHapticActionInfo hi = {XR_TYPE_HAPTIC_ACTION_INFO};
            hi.action = g_actions.hapticAction;
            hi.subactionPath = g_actions.handPaths[hand];
            if (XR_SUCCEEDED(xrApplyHapticFeedback(session, &hi, (const XrHapticBaseHeader *)&vib))) {
                g_actions.hapticsFired++;
            }
        }
    }

    // Throttled progress line (~every 2 s at 60 FPS) for headless-log runs.
    if (g_actions.syncCount % 120 == 1) {
        LOG_INFO("actions: sync #%llu L(valid=%d sel=%d %.2f,%.2f,%.2f) R(valid=%d sel=%d %.2f,%.2f,%.2f) haptics=%llu",
                 (unsigned long long)g_actions.syncCount,
                 g_actions.poseValid[0], g_actions.selectPressed[0],
                 g_actions.pose[0].position.x, g_actions.pose[0].position.y, g_actions.pose[0].position.z,
                 g_actions.poseValid[1], g_actions.selectPressed[1],
                 g_actions.pose[1].position.x, g_actions.pose[1].position.y, g_actions.pose[1].position.z,
                 (unsigned long long)g_actions.hapticsFired);
    }
}

// ============================================================================
// Stylus mode (ADR-034 Amendment 8) — optional, `--stylus` / DXR_STYLUS=1.
//
// Binds /interaction_profiles/logitech/mx_ink_stylus_logitech
// (XR_LOGITECH_mx_ink_stylus_interaction) on both hands through the shared
// test_apps/common/dxr_stylus.h and draws, for the hand that holds the pen,
// the tip marker (grows with tip force), the barrel and the aim ray with the
// textured cube, plus a three-axis jack at the tip and the ray as lines in the
// pressure colour (green = hovering, through yellow to red at full pressure,
// blue = docked), drawn with the grid pipeline. A rising edge of the front
// cluster click buzzes that hand. Drive it with the sim-stylus provider
// (DXR_INPUT_SIM_STYLUS_ENABLE=1) or any stylus input provider. Composes with
// --actions (both action sets are attached together).
// ============================================================================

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

//! @p extraSet: the --actions set to attach in the same call, or XR_NULL_HANDLE.
static bool SetupStylus(XrInstance instance, XrSession session, XrActionSet extraSet)
{
    if (!g_hasMxInkExt) {
        LOG_ERROR("stylus: XR_LOGITECH_mx_ink_stylus_interaction not available on this runtime");
        return false;
    }
    g_stylus.log = StylusLogToApp;
    if (!dxr::StylusSetup(g_stylus, instance, session, extraSet)) {
        return false;
    }
    // The --actions set's spaces wait for this attach (SetupActions deferred it).
    return extraSet == XR_NULL_HANDLE || CreateActionsSpaces(session);
}

// ============================================================================
// Quaternion helpers (same as cube_handle_vk_macos)
// ============================================================================

static void quat_from_yaw_pitch(float yaw, float pitch, XrQuaternionf* out) {
    float cy = cosf(yaw / 2.0f), sy = sinf(yaw / 2.0f);
    float cp = cosf(pitch / 2.0f), sp = sinf(pitch / 2.0f);
    out->w = cy * cp;
    out->x = cy * sp;
    out->y = sy * cp;
    out->z = -sy * sp;
}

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

// ============================================================================
// Texture path helper
// ============================================================================

static std::string GetTextureDir()
{
    char path[4096];
    uint32_t size = sizeof(path);
    if (_NSGetExecutablePath(path, &size) == 0) {
        std::string s(path);
        size_t pos = s.find_last_of('/');
        if (pos != std::string::npos)
            return s.substr(0, pos + 1) + "textures/";
    }
    return "textures/";
}

// ============================================================================
// Metal Shading Language shaders (embedded strings)
// ============================================================================

static const char *g_metalShaderSource = R"MSL(
#include <metal_stdlib>
using namespace metal;

// --- Cube shaders ---

struct CubeVertexIn {
    float3 pos      [[attribute(0)]];
    float4 color    [[attribute(1)]];
    float2 uv       [[attribute(2)]];
    float3 normal   [[attribute(3)]];
    float3 tangent  [[attribute(4)]];
};

struct CubeVertexOut {
    float4 position [[position]];
    float2 uv;
    float3 worldNormal;
    float3 worldTangent;
};

struct CubeUniforms {
    float4x4 mvp;
    float4x4 model;
};

vertex CubeVertexOut cube_vertex(CubeVertexIn in [[stage_in]],
                                  constant CubeUniforms &uniforms [[buffer(1)]])
{
    CubeVertexOut out;
    out.position = uniforms.mvp * float4(in.pos, 1.0);
    out.uv = in.uv;
    out.worldNormal = (uniforms.model * float4(in.normal, 0.0)).xyz;
    out.worldTangent = (uniforms.model * float4(in.tangent, 0.0)).xyz;
    return out;
}

fragment float4 cube_fragment(CubeVertexOut in [[stage_in]],
                               texture2d<float> basecolorTex [[texture(0)]],
                               texture2d<float> normalTex    [[texture(1)]],
                               texture2d<float> aoTex        [[texture(2)]],
                               sampler texSampler            [[sampler(0)]])
{
    float4 baseColor = basecolorTex.sample(texSampler, in.uv);
    float3 normalMap = normalTex.sample(texSampler, in.uv).xyz * 2.0 - 1.0;
    float ao = aoTex.sample(texSampler, in.uv).r;

    float3 N = normalize(in.worldNormal);
    float3 T = normalize(in.worldTangent);
    float3 B = cross(N, T);
    float3x3 TBN = float3x3(T, B, N);
    float3 normal = normalize(TBN * normalMap);

    float3 lightDir = normalize(float3(0.3, 0.5, 1.0));
    float diffuse = max(dot(normal, lightDir), 0.0) * 0.8 * ao;
    float ambient = 0.3 + 0.15 * ao;

    return float4(baseColor.rgb * (diffuse + ambient), 1.0);
}

// --- Grid shaders ---

struct GridVertexIn {
    float3 pos [[attribute(0)]];
};

struct GridVertexOut {
    float4 position [[position]];
};

struct GridUniforms {
    float4x4 mvp;
    float4 color;
};

vertex GridVertexOut grid_vertex(GridVertexIn in [[stage_in]],
                                 constant GridUniforms &uniforms [[buffer(1)]])
{
    GridVertexOut out;
    out.position = uniforms.mvp * float4(in.pos, 1.0);
    return out;
}

fragment float4 grid_fragment(GridVertexOut in [[stage_in]],
                               constant GridUniforms &uniforms [[buffer(1)]])
{
    return uniforms.color;
}
)MSL";

// ============================================================================
// Vertex data structures
// ============================================================================

struct CubeVertex {
    float pos[3];
    float color[4];
    float uv[2];
    float normal[3];
    float tangent[3];
};

struct GridVertex {
    float pos[3];
};

struct CubeUniforms {
    float mvp[16];
    float model[16];
};

struct GridUniforms {
    float mvp[16];
    float color[4];
};

struct EyeRenderParams {
    uint32_t viewportX, viewportY, width, height;
    float viewMat[16];
    float projMat[16];
};

// ============================================================================
// Cube geometry (24 verts, 36 indices — 6 faces with unique normals)
// ============================================================================

static const CubeVertex g_cubeVertices[] = {
    // Front face (Z+)
    {{-0.5f,-0.5f, 0.5f}, {1,1,1,1}, {0,1}, { 0, 0, 1}, { 1, 0, 0}},
    {{ 0.5f,-0.5f, 0.5f}, {1,1,1,1}, {1,1}, { 0, 0, 1}, { 1, 0, 0}},
    {{ 0.5f, 0.5f, 0.5f}, {1,1,1,1}, {1,0}, { 0, 0, 1}, { 1, 0, 0}},
    {{-0.5f, 0.5f, 0.5f}, {1,1,1,1}, {0,0}, { 0, 0, 1}, { 1, 0, 0}},
    // Back face (Z-)
    {{ 0.5f,-0.5f,-0.5f}, {1,1,1,1}, {0,1}, { 0, 0,-1}, {-1, 0, 0}},
    {{-0.5f,-0.5f,-0.5f}, {1,1,1,1}, {1,1}, { 0, 0,-1}, {-1, 0, 0}},
    {{-0.5f, 0.5f,-0.5f}, {1,1,1,1}, {1,0}, { 0, 0,-1}, {-1, 0, 0}},
    {{ 0.5f, 0.5f,-0.5f}, {1,1,1,1}, {0,0}, { 0, 0,-1}, {-1, 0, 0}},
    // Right face (X+)
    {{ 0.5f,-0.5f, 0.5f}, {1,1,1,1}, {0,1}, { 1, 0, 0}, { 0, 0,-1}},
    {{ 0.5f,-0.5f,-0.5f}, {1,1,1,1}, {1,1}, { 1, 0, 0}, { 0, 0,-1}},
    {{ 0.5f, 0.5f,-0.5f}, {1,1,1,1}, {1,0}, { 1, 0, 0}, { 0, 0,-1}},
    {{ 0.5f, 0.5f, 0.5f}, {1,1,1,1}, {0,0}, { 1, 0, 0}, { 0, 0,-1}},
    // Left face (X-)
    {{-0.5f,-0.5f,-0.5f}, {1,1,1,1}, {0,1}, {-1, 0, 0}, { 0, 0, 1}},
    {{-0.5f,-0.5f, 0.5f}, {1,1,1,1}, {1,1}, {-1, 0, 0}, { 0, 0, 1}},
    {{-0.5f, 0.5f, 0.5f}, {1,1,1,1}, {1,0}, {-1, 0, 0}, { 0, 0, 1}},
    {{-0.5f, 0.5f,-0.5f}, {1,1,1,1}, {0,0}, {-1, 0, 0}, { 0, 0, 1}},
    // Top face (Y+)
    {{-0.5f, 0.5f, 0.5f}, {1,1,1,1}, {0,1}, { 0, 1, 0}, { 1, 0, 0}},
    {{ 0.5f, 0.5f, 0.5f}, {1,1,1,1}, {1,1}, { 0, 1, 0}, { 1, 0, 0}},
    {{ 0.5f, 0.5f,-0.5f}, {1,1,1,1}, {1,0}, { 0, 1, 0}, { 1, 0, 0}},
    {{-0.5f, 0.5f,-0.5f}, {1,1,1,1}, {0,0}, { 0, 1, 0}, { 1, 0, 0}},
    // Bottom face (Y-)
    {{-0.5f,-0.5f,-0.5f}, {1,1,1,1}, {0,1}, { 0,-1, 0}, { 1, 0, 0}},
    {{ 0.5f,-0.5f,-0.5f}, {1,1,1,1}, {1,1}, { 0,-1, 0}, { 1, 0, 0}},
    {{ 0.5f,-0.5f, 0.5f}, {1,1,1,1}, {1,0}, { 0,-1, 0}, { 1, 0, 0}},
    {{-0.5f,-0.5f, 0.5f}, {1,1,1,1}, {0,0}, { 0,-1, 0}, { 1, 0, 0}},
};

static const uint16_t g_cubeIndices[] = {
     0, 1, 2,  2, 3, 0,   // front
     4, 5, 6,  6, 7, 4,   // back
     8, 9,10, 10,11, 8,   // right
    12,13,14, 14,15,12,   // left
    16,17,18, 18,19,16,   // top
    20,21,22, 22,23,20,   // bottom
};

// ============================================================================
// Grid geometry
// ============================================================================

static std::vector<GridVertex> BuildGridVertices()
{
    std::vector<GridVertex> verts;
    const int N = 10;
    const float S = 1.0f;
    const float Y = 0.0f;
    for (int i = -N; i <= N; i++) {
        float f = i * S;
        verts.push_back({{f, Y, -N * S}});
        verts.push_back({{f, Y,  N * S}});
        verts.push_back({{-N * S, Y, f}});
        verts.push_back({{ N * S, Y, f}});
    }
    return verts;
}

// ============================================================================
// Metal renderer
// ============================================================================

struct MetalRenderer {
    id<MTLDevice>              device;
    id<MTLCommandQueue>        commandQueue;
    id<MTLLibrary>             shaderLibrary;

    id<MTLRenderPipelineState> cubePipeline;
    id<MTLRenderPipelineState> gridPipeline;
    id<MTLDepthStencilState>   depthState;
    id<MTLDepthStencilState>   noDepthState; // XR_DXR_cursor_depth sprite: drawn last, never occluded

    id<MTLBuffer>              cubeVertexBuffer;
    id<MTLBuffer>              cubeIndexBuffer;
    id<MTLBuffer>              gridVertexBuffer;
    int                        gridVertexCount;

    id<MTLTexture>             textures[3]; // basecolor, normal, AO
    id<MTLSamplerState>        sampler;
    bool                       texturesLoaded;

    id<MTLTexture>             depthTexture;
    uint32_t                   depthWidth, depthHeight;

    float                      cubeRotation;
};

// ============================================================================
// Texture loading
// ============================================================================

static id<MTLTexture> LoadTextureFromFile(id<MTLDevice> device,
                                           id<MTLCommandQueue> queue,
                                           const char *path,
                                           uint8_t fallbackR, uint8_t fallbackG,
                                           uint8_t fallbackB)
{
    int w, h, channels;
    stbi_uc *pixels = stbi_load(path, &w, &h, &channels, 4);

    if (!pixels) {
        LOG_WARN("Texture not found: %s (using fallback)", path);
        w = h = 1;
        uint8_t fallback[4] = {fallbackR, fallbackG, fallbackB, 255};

        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                        width:1
                                                                                       height:1
                                                                                    mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> tex = [device newTextureWithDescriptor:desc];
        [tex replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 withBytes:fallback bytesPerRow:4];
        return tex;
    }

    // Full mip chain so the wood texture stays smooth under minification
    // (#396 W6 parity with cube_handle_gl_*'s glGenerateMipmap and the Win
    // D3D11/D3D12/VK renderers). Metal can GPU-generate the chain, so no CPU
    // box-filter (common/mip_chain.h) is needed here.
    NSUInteger mipLevels = 1;
    for (int d = (w > h ? w : h); d > 1; d >>= 1) mipLevels++;

    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:w
                                                                                   height:h
                                                                                mipmapped:(mipLevels > 1)];
    desc.mipmapLevelCount = mipLevels;
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [device newTextureWithDescriptor:desc];
    [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:pixels bytesPerRow:w * 4];

    if (mipLevels > 1) {
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
        [blit generateMipmapsForTexture:tex];
        [blit endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
    }

    stbi_image_free(pixels);
    LOG_INFO("Loaded texture: %s (%dx%d, %lu mips)", path, w, h,
             (unsigned long)mipLevels);
    return tex;
}

// ============================================================================
// Renderer setup
// ============================================================================

static bool InitRenderer(MetalRenderer &r)
{
    r.device = MTLCreateSystemDefaultDevice();
    if (!r.device) {
        LOG_ERROR("No Metal device available");
        return false;
    }
    LOG_INFO("Metal device: %s", r.device.name.UTF8String);

    r.commandQueue = [r.device newCommandQueue];

    NSError *error = nil;
    r.shaderLibrary = [r.device newLibraryWithSource:[NSString stringWithUTF8String:g_metalShaderSource]
                                             options:nil
                                               error:&error];
    if (!r.shaderLibrary) {
        LOG_ERROR("Shader compilation failed: %s", error.localizedDescription.UTF8String);
        return false;
    }

    // Cube vertex layout
    MTLVertexDescriptor *cubeVertDesc = [[MTLVertexDescriptor alloc] init];
    cubeVertDesc.attributes[0].format = MTLVertexFormatFloat3;
    cubeVertDesc.attributes[0].offset = offsetof(CubeVertex, pos);
    cubeVertDesc.attributes[0].bufferIndex = 0;
    cubeVertDesc.attributes[1].format = MTLVertexFormatFloat4;
    cubeVertDesc.attributes[1].offset = offsetof(CubeVertex, color);
    cubeVertDesc.attributes[1].bufferIndex = 0;
    cubeVertDesc.attributes[2].format = MTLVertexFormatFloat2;
    cubeVertDesc.attributes[2].offset = offsetof(CubeVertex, uv);
    cubeVertDesc.attributes[2].bufferIndex = 0;
    cubeVertDesc.attributes[3].format = MTLVertexFormatFloat3;
    cubeVertDesc.attributes[3].offset = offsetof(CubeVertex, normal);
    cubeVertDesc.attributes[3].bufferIndex = 0;
    cubeVertDesc.attributes[4].format = MTLVertexFormatFloat3;
    cubeVertDesc.attributes[4].offset = offsetof(CubeVertex, tangent);
    cubeVertDesc.attributes[4].bufferIndex = 0;
    cubeVertDesc.layouts[0].stride = sizeof(CubeVertex);

    // Grid vertex layout
    MTLVertexDescriptor *gridVertDesc = [[MTLVertexDescriptor alloc] init];
    gridVertDesc.attributes[0].format = MTLVertexFormatFloat3;
    gridVertDesc.attributes[0].offset = 0;
    gridVertDesc.attributes[0].bufferIndex = 0;
    gridVertDesc.layouts[0].stride = sizeof(GridVertex);

    // Cube pipeline
    {
        MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = [r.shaderLibrary newFunctionWithName:@"cube_vertex"];
        desc.fragmentFunction = [r.shaderLibrary newFunctionWithName:@"cube_fragment"];
        desc.vertexDescriptor = cubeVertDesc;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;

        r.cubePipeline = [r.device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!r.cubePipeline) {
            LOG_ERROR("Cube pipeline creation failed: %s", error.localizedDescription.UTF8String);
            return false;
        }
    }

    // Grid pipeline
    {
        MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = [r.shaderLibrary newFunctionWithName:@"grid_vertex"];
        desc.fragmentFunction = [r.shaderLibrary newFunctionWithName:@"grid_fragment"];
        desc.vertexDescriptor = gridVertDesc;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;

        r.gridPipeline = [r.device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!r.gridPipeline) {
            LOG_ERROR("Grid pipeline creation failed: %s", error.localizedDescription.UTF8String);
            return false;
        }
    }

    // Depth stencil state
    {
        MTLDepthStencilDescriptor *desc = [[MTLDepthStencilDescriptor alloc] init];
        desc.depthCompareFunction = MTLCompareFunctionLess;
        desc.depthWriteEnabled = YES;
        r.depthState = [r.device newDepthStencilStateWithDescriptor:desc];
        desc.depthCompareFunction = MTLCompareFunctionAlways;
        desc.depthWriteEnabled = NO;
        r.noDepthState = [r.device newDepthStencilStateWithDescriptor:desc];
    }

    // Sampler
    {
        MTLSamplerDescriptor *desc = [[MTLSamplerDescriptor alloc] init];
        desc.minFilter = MTLSamplerMinMagFilterLinear;
        desc.magFilter = MTLSamplerMinMagFilterLinear;
        // Trilinear: sample the GPU-generated mip chain so the wood texture
        // stays smooth under minification (#396 W6 parity with GL/Win).
        desc.mipFilter = MTLSamplerMipFilterLinear;
        desc.sAddressMode = MTLSamplerAddressModeRepeat;
        desc.tAddressMode = MTLSamplerAddressModeRepeat;
        r.sampler = [r.device newSamplerStateWithDescriptor:desc];
    }

    // Cube geometry
    r.cubeVertexBuffer = [r.device newBufferWithBytes:g_cubeVertices
                                               length:sizeof(g_cubeVertices)
                                              options:MTLResourceStorageModeShared];
    r.cubeIndexBuffer = [r.device newBufferWithBytes:g_cubeIndices
                                              length:sizeof(g_cubeIndices)
                                             options:MTLResourceStorageModeShared];

    // Grid geometry
    auto gridVerts = BuildGridVertices();
    r.gridVertexCount = (int)gridVerts.size();
    r.gridVertexBuffer = [r.device newBufferWithBytes:gridVerts.data()
                                               length:gridVerts.size() * sizeof(GridVertex)
                                              options:MTLResourceStorageModeShared];

    // Textures
    std::string texDir = GetTextureDir();
    r.textures[0] = LoadTextureFromFile(r.device, r.commandQueue,
                                         (texDir + "Wood_Crate_001_basecolor.jpg").c_str(),
                                         200, 200, 200);
    r.textures[1] = LoadTextureFromFile(r.device, r.commandQueue,
                                         (texDir + "Wood_Crate_001_normal.jpg").c_str(),
                                         128, 128, 255);
    r.textures[2] = LoadTextureFromFile(r.device, r.commandQueue,
                                         (texDir + "Wood_Crate_001_ambientOcclusion.jpg").c_str(),
                                         255, 255, 255);
    r.texturesLoaded = true;

    r.cubeRotation = 0.0f;
    r.depthTexture = nil;
    r.depthWidth = r.depthHeight = 0;

    LOG_INFO("Metal renderer initialized");
    return true;
}

// ============================================================================
// Ensure depth texture matches swapchain size
// ============================================================================

static void EnsureDepthTexture(MetalRenderer &r, uint32_t w, uint32_t h)
{
    if (r.depthTexture && r.depthWidth == w && r.depthHeight == h)
        return;

    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                    width:w
                                                                                   height:h
                                                                                mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    r.depthTexture = [r.device newTextureWithDescriptor:desc];
    r.depthWidth = w;
    r.depthHeight = h;
}

// ============================================================================
// Render scene into swapchain image
// ============================================================================

// ============================================================================
// XR_DXR_cursor_depth (ADR-046) — reference adoption.
//
// The app owns the depth: it answers "ray -> first cube hit" (RayHitCube) and
// displayxr-common's dxr::CursorDepth does the rest — the pointer as a canvas
// UV, the footprint rays from the outer eyes of the previous locate, the
// nearest hit, the struct chain on xrLocateViews, and hiding the OS cursor
// exactly while the depth cursor replaces it. By default (spec v5) the RUNTIME
// draws the cursor; DISPLAYXR_CURSOR_DEPTH_DRAW=app draws the crosshair here
// from the placement instead. Since spec v4 (ADR-046 Amendment 2) a cursor is
// drawn only while content pops out of the screen under it: over the floor,
// empty space or anything on/behind the glass, the OS cursor is the cursor.
// Opt out with DISPLAYXR_CURSOR_DEPTH=0;
// pick the anchor mode with DISPLAYXR_CURSOR_DEPTH_ANCHOR=hybrid|screen|world
// (unset = the runtime default, HYBRID).
// Spec v9 (ADR-046 Amendment 5): DISPLAYXR_CURSOR_DEPTH_RANGE=both chains
// XrCursorDepthRangeDXR so the cursor also follows content BEHIND the glass
// (unset / front = the default, never behind the glass). DISPLAYXR_CUBE_Z=<m>
// slides the cube along the locate space's z (negative = away from the
// viewer, behind the display plane) to give that something to rest on.
// ============================================================================

static const float kCubeSize = 0.06f;
static float g_cubeZ = 0.0f; // DISPLAYXR_CUBE_Z: the cube centre's z, locate-space metres
static const float kCursorHeight = 0.04f; // fraction of canvas height

struct CursorDepthDraw {
    bool active = false;
    XrPosef pose = {{0, 0, 0, 1}, {0, 0, 0}};
    float height = 0.0f;
};
static CursorDepthDraw g_cursorDraw;

// Slab test against the cube as RenderScene places it: centred at
// (0, size/2, g_cubeZ), edge `size`, rotated `rot` about +Y (mat4_rotation_y).
static bool RayHitCube(const XrVector3f &o, const XrVector3f &d, float rot, float &tOut)
{
    const float c = cosf(rot), s = sinf(rot), h = kCubeSize * 0.5f;
    // local = R^T (world - centre); R's columns are (c,0,-s), (0,1,0), (s,0,c).
    const float ox = o.x, oy = o.y - h, oz = o.z - g_cubeZ;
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

static void DrawCursorSprite(MetalRenderer &r, id<MTLRenderCommandEncoder> enc, const float vp_mat[16])
{
    // Crosshair + small square, in the sprite's XY plane, unit = sprite height.
    static const GridVertex lines[] = {
        {{-0.5f, 0.0f, 0.0f}}, {{-0.15f, 0.0f, 0.0f}}, {{0.15f, 0.0f, 0.0f}}, {{0.5f, 0.0f, 0.0f}},
        {{0.0f, -0.5f, 0.0f}}, {{0.0f, -0.15f, 0.0f}}, {{0.0f, 0.15f, 0.0f}}, {{0.0f, 0.5f, 0.0f}},
        {{-0.15f, -0.15f, 0.0f}}, {{0.15f, -0.15f, 0.0f}}, {{0.15f, -0.15f, 0.0f}}, {{0.15f, 0.15f, 0.0f}},
        {{0.15f, 0.15f, 0.0f}}, {{-0.15f, 0.15f, 0.0f}}, {{-0.15f, 0.15f, 0.0f}}, {{-0.15f, -0.15f, 0.0f}},
    };
    float poseMat[16], scale[16], model[16];
    mat4_model_from_xr_pose(poseMat, g_cursorDraw.pose);
    mat4_scaling(scale, g_cursorDraw.height);
    mat4_multiply(model, poseMat, scale);

    GridUniforms uniforms;
    mat4_multiply(uniforms.mvp, vp_mat, model);
    uniforms.color[0] = 1.0f;
    uniforms.color[1] = 0.85f;
    uniforms.color[2] = 0.1f;
    uniforms.color[3] = 1.0f;

    [enc setDepthStencilState:r.noDepthState];
    [enc setRenderPipelineState:r.gridPipeline];
    [enc setVertexBytes:lines length:sizeof(lines) atIndex:0];
    [enc setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:1];
    [enc setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:1];
    [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:sizeof(lines) / sizeof(lines[0])];
    [enc setDepthStencilState:r.depthState];
}

// MANUAL eye-tracking demo (T: MANAGED <-> MANUAL, L: cycle the tracking-loss
// preset): the shared director (test_apps/common/tracking_loss_director.h)
// eases the rig's ipdFactor to 0 on face loss, and a zero-disparity status
// bar + text label show the mode and phase. Same keys and log lines as
// cube_handle_d3d11_win.
static dxr_demo::TrackingLossDirector g_lossDirector;
static dxr_demo::ModeTrackingWatch g_modeTracking; // the active mode's hasTracking
static bool g_lossPresetCycleRequested = false;

//! What RenderScene draws as the status bar (set by the frame loop).
struct StatusBar {
    bool enabled = false;
    float fraction = 1.0f; // bar length = depth factor
    float rgb[3] = {};     // display-referred (the app renders through a UNORM view)
    char label[64] = "";   // TrackingLossDirector::BarLabel, drawn under the bar
};
static StatusBar g_statusBar;

/*!
 * The status bar + its label for one view: the SAME pixel rects in every view
 * (zero disparity, so they sit on the screen plane). Rects are drawn as
 * NDC quads through the grid pipeline (solid colour) with depth off; pixel
 * edges map to pixel edges, so the 5x7 glyphs stay exact.
 */
static void DrawStatusBar(MetalRenderer &r, id<MTLRenderCommandEncoder> enc, const EyeRenderParams &eye)
{
    if (!g_statusBar.enabled) {
        return;
    }
    static id<MTLDepthStencilState> noDepth = nil;
    if (noDepth == nil) {
        MTLDepthStencilDescriptor *d = [[MTLDepthStencilDescriptor alloc] init];
        d.depthCompareFunction = MTLCompareFunctionAlways;
        d.depthWriteEnabled = NO;
        noDepth = [r.device newDepthStencilStateWithDescriptor:d];
    }
    const int vx = (int)eye.viewportX, vy = (int)eye.viewportY;
    const int vw = (int)eye.width, vh = (int)eye.height;
    if (vw <= 0 || vh <= 0) {
        return;
    }
    const int tileR = vx + vw, tileB = vy + vh;

    std::vector<GridVertex> verts;
    struct Batch { size_t first, count; float rgb[3]; };
    Batch batches[3];
    int nb = 0;
    auto add = [&](int x, int y, int w, int h) {
        if (x + w > tileR) w = tileR - x;
        if (y + h > tileB) h = tileB - y;
        if (w <= 0 || h <= 0) return;
        // Pixel rect -> NDC of this view's viewport (Metal: y down in pixels, up in NDC).
        const float x0 = (float)(x - vx) / vw * 2.0f - 1.0f, x1 = (float)(x + w - vx) / vw * 2.0f - 1.0f;
        const float y0 = 1.0f - (float)(y - vy) / vh * 2.0f, y1 = 1.0f - (float)(y + h - vy) / vh * 2.0f;
        const GridVertex q[6] = {{{x0, y0, 0}}, {{x1, y0, 0}}, {{x0, y1, 0}},
                                 {{x1, y0, 0}}, {{x1, y1, 0}}, {{x0, y1, 0}}};
        verts.insert(verts.end(), q, q + 6);
    };
    auto begin = [&](float cr, float cg, float cb) {
        batches[nb] = {verts.size(), 0, {cr, cg, cb}};
    };
    auto end = [&]() {
        batches[nb].count = verts.size() - batches[nb].first;
        nb++;
    };

    // The bar: top-left of the view, 60% wide at full depth, 3% tall.
    const int h = vh / 33 > 8 ? vh / 33 : 8;
    int w = (int)(vw * 0.6f * g_statusBar.fraction);
    if (w < h) w = h; // a square stub when flat, so the colour still reads
    const int bx = vx + vw / 20, by = vy + vh / 20;
    begin(g_statusBar.rgb[0], g_statusBar.rgb[1], g_statusBar.rgb[2]);
    add(bx, by, w, h);
    end();

    // Its label, just under the bar: an opaque dark chip, then white text.
    const char *label = g_statusBar.label;
    const int lx = bx, ly = by + h + h / 3;
    const int unit = dxr_demo::BarFontTextWidth(label, 1);
    if (unit > 0 && lx < tileR && ly < tileB) {
        int px = h / 9; // glyph = 7 font pixels, chip = 9: as tall as the bar
        const int fit = (tileR - lx) / (unit + 4);
        if (px > fit) px = fit;
        if (px < 1) px = 1;
        begin(0.06f, 0.06f, 0.06f);
        add(lx, ly, dxr_demo::BarFontTextWidth(label, px) + 4 * px, 9 * px);
        end();
        begin(1.0f, 1.0f, 1.0f);
        dxr_demo::BarFontText(label, lx + 2 * px, ly + px, px, add);
        end();
    }
    if (verts.empty()) {
        return;
    }
    id<MTLBuffer> vb = [r.device newBufferWithBytes:verts.data()
                                             length:verts.size() * sizeof(GridVertex)
                                            options:MTLResourceStorageModeShared];
    static const float kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    [enc setDepthStencilState:noDepth];
    [enc setRenderPipelineState:r.gridPipeline];
    [enc setVertexBuffer:vb offset:0 atIndex:0];
    for (int i = 0; i < nb; i++) {
        if (batches[i].count == 0) continue;
        GridUniforms u;
        memcpy(u.mvp, kIdentity, sizeof(u.mvp));
        u.color[0] = batches[i].rgb[0];
        u.color[1] = batches[i].rgb[1];
        u.color[2] = batches[i].rgb[2];
        u.color[3] = 1.0f;
        [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
        [enc setFragmentBytes:&u length:sizeof(u) atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:batches[i].first vertexCount:batches[i].count];
    }
    [enc setDepthStencilState:r.depthState];
}

// depthTarget: nil renders into the app's private depth texture (the
// default). Non-nil is the XR_KHR_composition_layer_depth swapchain image the
// app submits (DISPLAYXR_CURSOR_DEPTH_SOURCE=layer), so its depth is STORED.
static void RenderScene(MetalRenderer &r, id<MTLTexture> target,
                         const EyeRenderParams *eyes, int eyeCount,
                         id<MTLTexture> depthTarget = nil)
{
    if (depthTarget == nil)
        EnsureDepthTexture(r, (uint32_t)target.width, (uint32_t)target.height);

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = target;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    // Transparent-background mode (DISPLAYXR_TRANSPARENT_BG=1) clears RGBA(0,0,0,0)
    // so the desktop shows through everywhere the cube isn't drawn. Pairs with
    // XrCocoaWindowBindingCreateInfoDXR.transparentBackgroundEnabled = XR_TRUE.
    static const bool transparent_bg = []() {
        const char *e = getenv("DISPLAYXR_TRANSPARENT_BG");
        return e != nullptr && *e != '\0' && *e != '0';
    }();
    rpd.colorAttachments[0].clearColor = transparent_bg
        ? MTLClearColorMake(0.0, 0.0, 0.0, 0.0)
        : MTLClearColorMake(0.05, 0.05, 0.08, 1.0);
    rpd.depthAttachment.texture = depthTarget != nil ? depthTarget : r.depthTexture;
    rpd.depthAttachment.loadAction = MTLLoadActionClear;
    rpd.depthAttachment.storeAction = depthTarget != nil ? MTLStoreActionStore : MTLStoreActionDontCare;
    rpd.depthAttachment.clearDepth = 1.0;

    id<MTLCommandBuffer> cmdBuf = [r.commandQueue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cmdBuf renderCommandEncoderWithDescriptor:rpd];

    [enc setDepthStencilState:r.depthState];

    for (int e = 0; e < eyeCount; e++) {
        const EyeRenderParams &eye = eyes[e];

        MTLViewport vp = {
            (double)eye.viewportX, (double)eye.viewportY,
            (double)eye.width, (double)eye.height,
            0.0, 1.0
        };
        [enc setViewport:vp];

        MTLScissorRect scissor = {eye.viewportX, eye.viewportY, eye.width, eye.height};
        [enc setScissorRect:scissor];

        float vp_mat[16];
        mat4_multiply(vp_mat, eye.projMat, eye.viewMat);

        // --- Draw cube ---
        {
            const float cubeSize = kCubeSize;
            const float cubeHeight = cubeSize / 2.0f;
            float model[16], rotation[16], translation[16], scale[16], tmp[16];
            mat4_scaling(scale, cubeSize);
            mat4_rotation_y(rotation, r.cubeRotation);
            mat4_translation(translation, 0.0f, cubeHeight, g_cubeZ);
            mat4_multiply(tmp, scale, rotation);
            mat4_multiply(model, translation, tmp);

            CubeUniforms uniforms;
            mat4_multiply(uniforms.mvp, vp_mat, model);
            memcpy(uniforms.model, model, sizeof(model));

            [enc setRenderPipelineState:r.cubePipeline];
            [enc setVertexBuffer:r.cubeVertexBuffer offset:0 atIndex:0];
            [enc setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:1];
            [enc setFragmentTexture:r.textures[0] atIndex:0];
            [enc setFragmentTexture:r.textures[1] atIndex:1];
            [enc setFragmentTexture:r.textures[2] atIndex:2];
            [enc setFragmentSamplerState:r.sampler atIndex:0];

            [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                            indexCount:36
                             indexType:MTLIndexTypeUInt16
                           indexBuffer:r.cubeIndexBuffer
                     indexBufferOffset:0];
        }

        // --- Draw controller markers (#823 actions mode) ---
        if (g_actionsMode) {
            for (int hand = 0; hand < 2; hand++) {
                if (!g_actions.poseValid[hand]) {
                    continue;
                }
                // Small cube at the grip pose; grows while select is held.
                const float scl = g_actions.selectPressed[hand] ? 0.035f : 0.02f;
                float model[16], poseMat[16], scale[16];
                mat4_scaling(scale, scl);
                mat4_model_from_xr_pose(poseMat, g_actions.pose[hand]);
                mat4_multiply(model, poseMat, scale);

                CubeUniforms uniforms;
                mat4_multiply(uniforms.mvp, vp_mat, model);
                memcpy(uniforms.model, model, sizeof(model));

                [enc setRenderPipelineState:r.cubePipeline];
                [enc setVertexBuffer:r.cubeVertexBuffer offset:0 atIndex:0];
                [enc setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:1];
                [enc setFragmentTexture:r.textures[0] atIndex:0];
                [enc setFragmentTexture:r.textures[1] atIndex:1];
                [enc setFragmentTexture:r.textures[2] atIndex:2];
                [enc setFragmentSamplerState:r.sampler atIndex:0];
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                indexCount:36
                                 indexType:MTLIndexTypeUInt16
                               indexBuffer:r.cubeIndexBuffer
                         indexBufferOffset:0];
            }
        }

        // --- Draw hand joint markers (#825 hands mode) ---
        // A tiny cube at each tracked joint (26/hand), sized by the
        // runtime-reported joint radius.
        if (g_handsMode) {
            const XrSpaceLocationFlags needed =
                XR_SPACE_LOCATION_POSITION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
            for (int hand = 0; hand < 2; hand++) {
                if (!g_hands.active[hand]) {
                    continue;
                }
                for (uint32_t j = 0; j < XR_HAND_JOINT_COUNT_EXT; j++) {
                    const XrHandJointLocationEXT &jl = g_hands.joints[hand][j];
                    if ((jl.locationFlags & needed) != needed) {
                        continue;
                    }
                    const float scl = jl.radius > 0.001f ? jl.radius : 0.008f;
                    float model[16], poseMat[16], scale[16];
                    mat4_scaling(scale, scl);
                    mat4_model_from_xr_pose(poseMat, jl.pose);
                    mat4_multiply(model, poseMat, scale);

                    CubeUniforms uniforms;
                    mat4_multiply(uniforms.mvp, vp_mat, model);
                    memcpy(uniforms.model, model, sizeof(model));

                    [enc setRenderPipelineState:r.cubePipeline];
                    [enc setVertexBuffer:r.cubeVertexBuffer offset:0 atIndex:0];
                    [enc setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:1];
                    [enc setFragmentTexture:r.textures[0] atIndex:0];
                    [enc setFragmentTexture:r.textures[1] atIndex:1];
                    [enc setFragmentTexture:r.textures[2] atIndex:2];
                    [enc setFragmentSamplerState:r.sampler atIndex:0];
                    [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                    indexCount:36
                                     indexType:MTLIndexTypeUInt16
                                   indexBuffer:r.cubeIndexBuffer
                             indexBufferOffset:0];
                }
            }
        }

        // --- Draw the pen (stylus mode) ---
        // Boxes with the textured cube; the pressure-coloured jack + ray with
        // the grid pipeline (two vertices per line, no extra pipeline).
        if (g_stylusMode) {
            for (int i = 0; i < g_stylusDraws.boxCount; i++) {
                CubeUniforms uniforms;
                mat4_multiply(uniforms.mvp, vp_mat, g_stylusDraws.boxes[i].model);
                memcpy(uniforms.model, g_stylusDraws.boxes[i].model, sizeof(uniforms.model));

                [enc setRenderPipelineState:r.cubePipeline];
                [enc setVertexBuffer:r.cubeVertexBuffer offset:0 atIndex:0];
                [enc setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:1];
                [enc setFragmentTexture:r.textures[0] atIndex:0];
                [enc setFragmentTexture:r.textures[1] atIndex:1];
                [enc setFragmentTexture:r.textures[2] atIndex:2];
                [enc setFragmentSamplerState:r.sampler atIndex:0];
                [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                                indexCount:36
                                 indexType:MTLIndexTypeUInt16
                               indexBuffer:r.cubeIndexBuffer
                         indexBufferOffset:0];
            }
            [enc setRenderPipelineState:r.gridPipeline];
            for (int i = 0; i < g_stylusDraws.lineCount; i++) {
                const dxr::StylusLine &l = g_stylusDraws.lines[i];
                const GridVertex seg[2] = {{{l.p0[0], l.p0[1], l.p0[2]}}, {{l.p1[0], l.p1[1], l.p1[2]}}};
                GridUniforms uniforms;
                memcpy(uniforms.mvp, vp_mat, sizeof(uniforms.mvp));
                memcpy(uniforms.color, l.color, sizeof(uniforms.color));
                [enc setVertexBytes:seg length:sizeof(seg) atIndex:0];
                [enc setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:1];
                [enc setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:1];
                [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:2];
            }
        }

        // --- Draw grid ---
        {
            const float gridScale = 0.05f;
            float gridScl[16], gridMvp[16];
            mat4_scaling(gridScl, gridScale);
            mat4_multiply(gridMvp, vp_mat, gridScl);

            GridUniforms uniforms;
            memcpy(uniforms.mvp, gridMvp, sizeof(gridMvp));
            uniforms.color[0] = 0.3f;
            uniforms.color[1] = 0.3f;
            uniforms.color[2] = 0.35f;
            uniforms.color[3] = 1.0f;

            [enc setRenderPipelineState:r.gridPipeline];
            [enc setVertexBuffer:r.gridVertexBuffer offset:0 atIndex:0];
            [enc setVertexBytes:&uniforms length:sizeof(uniforms) atIndex:1];
            [enc setFragmentBytes:&uniforms length:sizeof(uniforms) atIndex:1];

            [enc drawPrimitives:MTLPrimitiveTypeLine vertexStart:0 vertexCount:r.gridVertexCount];
        }

        // --- Depth-aware cursor (XR_DXR_cursor_depth): last, never occluded ---
        if (g_cursorDraw.active) {
            DrawCursorSprite(r, enc, vp_mat);
        }

        // --- MANUAL demo status bar + label (zero disparity) ---
        DrawStatusBar(r, enc, eye);
    }

    [enc endEncoding];

    [cmdBuf commit];
    [cmdBuf waitUntilCompleted];
}

// ============================================================================
// Globals
// ============================================================================

static volatile bool g_running = true;
static NSWindow *g_window = nil;
static NSView *g_metalView = nil;

// Input state (mirrors cube_handle_vk_macos)
struct InputState {
    float yaw = 0.0f, pitch = 0.0f;
    bool keyW = false, keyA = false, keyS = false, keyD = false;
    bool keyE = false, keyQ = false;
    float cameraPosX = 0.0f, cameraPosY = 0.0f, cameraPosZ = 0.0f;
    bool resetViewRequested = false;
    ViewParams viewParams;
    bool hudVisible = true;
    // Rendering mode REQUESTS — single source of truth lives on the runtime
    // side (read back as app.currentModeIndex after the runtime's
    // XrEventDataRenderingModeChangedDXR lands). Keys emit transient requests;
    // the actual current mode is never mirrored here.
    uint32_t renderingModeCount = 0;             // mirror of app.renderingModeCount for keypress bounds
    bool cycleRenderingModeRequested = false;    // V key
    int32_t absoluteRenderingModeRequested = -1; // 0-8 keys; -1 = none
    bool cameraMode = false;
    float nominalViewerZ = 0.5f;
    // Disturbance-free rig round-trip (C) + absolute reset (SPACE) — delegated
    // to the shared displayxr-common helper (common/rig_mode.{h,cpp}). The C key
    // sets the request; the conversion runs in UpdateCameraMovement using the
    // CANVAS size + initial vHeight fed in below.
    bool rigModeToggleRequested = false;
    float canvasWidthM = 0.0f;
    float canvasHeightM = 0.0f;
    float initialVirtualDisplayHeight = 0.0f;
    // 'I' key: snapshot the **app's projection-layer atlas only** (cols ×
    // rows × renderW × renderH) to ~/Pictures/DisplayXR/<app>-<N>_
    // <cols>x<rows>.png. One projection layer; HUD / window-space layers
    // and per-eye disparity are NOT included. Skipped for 1×1. For the
    // runtime's full post-compose atlas use the trigger file
    // $TMPDIR/displayxr_atlas_trigger (see issue #210).
    bool captureAtlasRequested = false;
    bool eyeTrackingModeToggleRequested = false; // T: MANAGED <-> MANUAL
};
// Cube test apps start with the WSUI HUD hidden — it skews perf comparisons
// against HUD-less apps (avatar, Unity). Shift+Tab shows it when wanted.
static InputState g_input = [] { InputState s; s.hudVisible = false; return s; }();
// Smooth 2D<->3D disparity ramp (displayxr-common mode_switch.h). macOS has its
// own AppXrSession/InputState, not the Windows-only XrSessionManager, so it calls
// the platform-neutral dxr::ModeSwitch::step() directly (defaults: 0.18 s).
static dxr::ModeSwitch g_modeSwitch;
// DXR_TEST_MODE_TOGGLE_S: scripted 3D<->2D toggles + per-frame ramp trace.
static dxr_test::ModeSwitchToggleKnob g_modeSwitchKnob;
static const float CAMERA_HALF_TAN_VFOV = 0.32491969623f; // tan(18deg) -> 36deg vFOV

// HUD window-space layer (XR_EXT_window_space_layer): a fractional-window-space
// quad with per-eye disparity. Replaces the legacy NSView overlay so the runtime
// composes the HUD through the proper extension path on macOS, matching Windows.
static const uint32_t HUD_PIXEL_WIDTH = 380;
static const uint32_t HUD_PIXEL_HEIGHT = 470;
static const float HUD_WIDTH_FRACTION = 0.20f;

// Performance stats
static double g_avgFrameTime = 0.0;
static float g_hudUpdateTimer = 0.0f;
static uint32_t g_windowW = 1512, g_windowH = 823;

// ============================================================================
// #439 Phase 3 — handle + mask + Local2D layer modes (§8 cases 2/3/4)
// ============================================================================
// DXR_LOCAL2D_PANEL=1  — submit a Local2D panel layer (case 3: layer-only,
//                        IMPLICIT mask from the panel rect, zero mask calls).
// DXR_LOCAL2D_MASK=1   — additionally create + submit an explicit Tier-2
//                        mask with 3D island rects (case 2: the first
//                        handle + mask + layer app — islands weave, panel
//                        crisp, desktop visible where neither covers).
// DXR_LOCAL2D_PANEL2=1 — additionally submit a second, overlapping panel
//                        with XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT
//                        (case 4: list-order stacking + alpha fringing).
static bool g_l2dPanel = false;
static bool g_l2dMask = false;
static bool g_l2dPanel2 = false;
static bool g_l2dActive = false;   // set once panels (+ optional mask) are live

// #1581 — DXR_TEST_QUAD=1 submits real XrCompositionLayerQuad layers so the
// Metal quad pass can be judged on pixels. Default OFF: without it this app's
// layer list is byte-identical to before.
//
// Three quads, all sharing one deliberately NON-symmetric 256x256 probe
// texture (coloured checker, a large "Q" with its tail bottom-right, four
// distinct corner blocks, an 8 px white border, and a half-alpha quadrant).
//
// The three cover the three OpenXR 10.6.2 blend outcomes exactly once each,
// and the LABELS ARE THE FLAGS (#1621 — they were not: (A) said "STRAIGHT
// alpha" while setting only SOURCE_ALPHA_BIT, which the finalised rule reads
// as PREMULTIPLIED, so the expected pixel values derived from it were wrong):
//   (A) SOURCE_ALPHA | UNPREMULTIPLIED -> STRAIGHT. LOCAL space,
//       axis-aligned, BOTH eyes. The measurement / alpha / stereo-disparity
//       quad; the probe texture's bytes ARE straight alpha, so this is the
//       one whose composite is predictable by hand.
//   (B) no blend flags -> OPAQUE_COVER. LOCAL space, yawed -15 deg about up,
//       BOTH eyes. Covers what is under it in COLOUR AND ALPHA, so its
//       half-alpha quadrant is fully opaque and its atlas alpha is 255 —
//       also a world-locked non-fronto-parallel case.
//   (C) SOURCE_ALPHA alone -> PREMULTIPLIED. LOCAL space, LEFT EYE ONLY —
//       the eye-visibility check (see the submission site for why it is not
//       VIEW space), and the premultiplied blend state. The texture is
//       straight-alpha, so its half-alpha quadrant reads BRIGHTER here than
//       in (A); that is the rule being exercised, not a defect.
// Sizes and positions are fractions of the CANVAS, not absolute metres: a 3D
// display's Kooima frustum is narrow and strongly off-axis, so metre-scale
// poses tuned for an HMD land off-tile. See the submission site.
static bool g_quadTest = false;
static bool g_quadActive = false;
static XrSwapchain g_quadSwapchain = XR_NULL_HANDLE;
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
// #1601 — DXR_TEST_QUAD_ARRAY=1 is a SEPARATE, much simpler probe from
// DXR_TEST_QUAD above, and deliberately so: this one exists to answer exactly
// one question with one pixel comparison, and mixing it into the three-quad
// blend probe would make both harder to read. DXR_TEST_QUAD's layer list stays
// byte-identical whether or not this is set.
//
// ONE swapchain with arraySize = 2: slice 0 filled solid BLUE, slice 1 solid
// YELLOW. Two quads side by side, same swapchain, same imageRect, differing
// ONLY in subImage.imageArrayIndex (left = 0, right = 1).
//
//   fixed    -> left BLUE,  right YELLOW
//   unfixed  -> left BLUE,  right BLUE   (the right quad samples slice 0)
//
// That is the conformance Subimage oracle ("bottom row reads 7-12, not 1-6
// again") reduced to a hue comparison between two rectangles.
//
// The discriminator is deliberately HUE, never alpha. Captures run
// u_image_force_opaque_rgba8 by default (#425), which stamps alpha to 255 and
// would make any alpha-based oracle read the same on a fixed and an unfixed
// build — vacuous, and exactly the trap this is written to avoid. Both fills
// are fully opaque and both quads are OPAQUE_COVER (layerFlags = 0), so the
// composite cannot tint either one: what lands in the atlas is the slice's own
// colour or it is a bug.
static bool g_quadArrayTest = false;
static bool g_quadArrayActive = false;
static XrSwapchain g_quadArraySwapchain = XR_NULL_HANDLE;
static const uint32_t kQuadArrayTexSize = 128;
// Solid fills, far apart in every channel so a capture read cannot confuse
// them, and neither is close to the cube, the checker probe or the clear.
static const uint8_t kSlice0BGRA[4] = {255, 40, 0, 255};  // BLUE  (B=255, R=0)
static const uint8_t kSlice1BGRA[4] = {0, 220, 255, 255}; // YELLOW (B=0, R=255)

static long g_frameCounter = 0;
static const int g_l2dActivationFrame = 10;
static uint32_t g_renderW = 0, g_renderH = 0;

// Cached HUD section strings, refreshed at HUD throttle rate (~2 Hz).
static std::wstring g_hudSessionText, g_hudModeText, g_hudPerfText;
static std::wstring g_hudDisplayText, g_hudEyeText, g_hudCameraText;
static std::wstring g_hudStereoText, g_hudHelpText;

static void SignalHandler(int)
{
    g_running = false;
}

// ============================================================================
// macOS window creation (CAMetalLayer-backed NSView)
// ============================================================================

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
    return NSTerminateCancel;
}
@end

@interface AppWindowDelegate : NSObject <NSWindowDelegate>
@end
@implementation AppWindowDelegate
- (BOOL)windowShouldClose:(NSWindow *)sender {
    (void)sender;
    g_running = false;
    return NO;
}
@end

static AppDelegate *g_appDelegate = nil;
static AppWindowDelegate *g_windowDelegate = nil;

// Test knob (multi-screen segments): place the window's CONTENT rect at
// x,y,w,h in top-down global points (origin = the main display's top-left,
// the CGDisplayBounds / XrDisplayDesktopPositionDXR space) so a window can be
// made to straddle two displays without dragging. Read from @p env_name;
// false when unset or malformed.
static bool ApplyTestWindowRect(const char *env_name)
{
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

static bool CreateMacOSWindow(uint32_t width, uint32_t height, int32_t screenLeft, int32_t screenTop)
{
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        g_appDelegate = [[AppDelegate alloc] init];
        [NSApp setDelegate:g_appDelegate];

        // INV-1.3: open on the 3D panel. (screenLeft, screenTop) is the panel
        // top-left in top-down global coordinates (origin = primary top-left,
        // XrDisplayDesktopPositionDXR); flip into AppKit's bottom-up space.
        // (0,0) = primary — the titled window is auto-constrained below the
        // menu bar, so it is always a safe create position.
        NSUInteger style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                           NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable;
        // Resolve the NSScreen that holds the panel's top-left, and put the
        // WHOLE window (title bar included) inside its visibleFrame. Placing
        // the content top AT the panel top pushes the title bar off-screen,
        // and AppKit then re-constrains the window onto [NSScreen mainScreen]
        // — whichever screen has focus at launch, i.e. often the laptop.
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

        [g_window setTitle:@"Metal Cube — Metal Native Compositor (External Window)"];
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

    LOG_INFO("Created macOS window (%ux%u) with CAMetalLayer-backed view", width, height);
    return true;
}

// ============================================================================
// macOS event pump (input handling)
// ============================================================================

static void PumpMacOSEvents()
{
    @autoreleasepool {
        NSEvent *event;
        while ((event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                           untilDate:nil
                                              inMode:NSDefaultRunLoopMode
                                             dequeue:YES]) != nil) {
            NSEventType type = [event type];

            // Left-button camera input: AppMetalView mouseDown:/mouseDragged:.
            if (type == NSEventTypeScrollWheel) {
                float dy = (float)[event scrollingDeltaY];
                float factor = (dy > 0) ? 1.1f : (1.0f / 1.1f);
                NSUInteger scrollMods = [event modifierFlags];
                if (scrollMods & NSEventModifierFlagShift) {
                    // Edit steadyIpdFactor (the ModeSwitch ramp target); seed
                    // ipdFactor in lockstep for the idle/non-ramp render path.
                    float v = g_input.viewParams.steadyIpdFactor * factor;
                    if (v < 0.0f) v = 0.0f;
                    if (v > 1.0f) v = 1.0f;
                    g_input.viewParams.steadyIpdFactor = v;
                    g_input.viewParams.ipdFactor = v;
                } else if (scrollMods & NSEventModifierFlagControl) {
                    g_input.viewParams.parallaxFactor *= factor;
                    if (g_input.viewParams.parallaxFactor < 0.0f) g_input.viewParams.parallaxFactor = 0.0f;
                    if (g_input.viewParams.parallaxFactor > 1.0f) g_input.viewParams.parallaxFactor = 1.0f;
                } else if (scrollMods & NSEventModifierFlagOption) {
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
            } else if (type == NSEventTypeKeyDown) {
                if ([[event characters] length] > 0) {
                    unichar ch = tolower([[event characters] characterAtIndex:0]);
                    bool isRepeat = [event isARepeat];
                    if (ch == 27) { g_running = false; }
                    else if (ch == 'w') { g_input.keyW = true; }
                    else if (ch == 'a') { g_input.keyA = true; }
                    else if (ch == 's') { g_input.keyS = true; }
                    else if (ch == 'd') { g_input.keyD = true; }
                    else if (ch == 'e') { g_input.keyE = true; }
                    else if (ch == 'q') { g_input.keyQ = true; }
                    else if (ch == ' ') { g_input.resetViewRequested = true; }
                    else if ([event keyCode] == 48 /* kVK_Tab */ && !isRepeat &&
                             ([event modifierFlags] & NSEventModifierFlagShift)) {
                        // SHIFT+TAB so bare TAB stays free for the workspace shell's
                        // focus-cycle binding (matches the Windows test apps).
                        // NSEvent.characters returns 0x19 (NSBackTabCharacter) for
                        // SHIFT+TAB, not '\t' — gate on the hardware keyCode.
                        g_input.hudVisible = !g_input.hudVisible;
                    }
                    else if (ch == 'v' && !isRepeat) {
                        g_input.cycleRenderingModeRequested = true;
                    }
                    else if ((ch == 'i' || ch == 'I') && !isRepeat) {
                        g_input.captureAtlasRequested = true;
                    }
                    else if (ch == 't' && !isRepeat) {
                        g_input.eyeTrackingModeToggleRequested = true;
                    }
                    else if (ch == 'l' && !isRepeat) {
                        g_lossPresetCycleRequested = true;
                    }
                    else if (ch == 'c' && !isRepeat) {
                        // Disturbance-free rig round-trip — the conversion runs
                        // in UpdateCameraMovement (it has the canvas size).
                        g_input.rigModeToggleRequested = true;
                    }
                    else if (ch >= '0' && ch <= '8' && !isRepeat) {
                        g_input.absoluteRenderingModeRequested = (int32_t)(ch - '0');
                    }
                }
            } else if (type == NSEventTypeKeyUp) {
                if ([[event characters] length] > 0) {
                    unichar ch = tolower([[event characters] characterAtIndex:0]);
                    if (ch == 'w') g_input.keyW = false;
                    else if (ch == 'a') g_input.keyA = false;
                    else if (ch == 's') g_input.keyS = false;
                    else if (ch == 'd') g_input.keyD = false;
                    else if (ch == 'e') g_input.keyE = false;
                    else if (ch == 'q') g_input.keyQ = false;
                }
            }

            // Forward non-key events to NSApp; skip key events to prevent beep
            if (type != NSEventTypeKeyDown && type != NSEventTypeKeyUp) {
                [NSApp sendEvent:event];
            }
        }

        // Update window pixel size (Retina-aware)
        if (g_window != nil) {
            NSSize contentSize = [[g_window contentView] bounds].size;
            CGFloat backingScale = [g_window backingScaleFactor];
            g_windowW = (uint32_t)(contentSize.width * backingScale);
            g_windowH = (uint32_t)(contentSize.height * backingScale);
        }
    }
}

// ============================================================================
// Camera movement (ported from cube_handle_vk_macos)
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
    XrSwapchain swapchain;
    int64_t format;
    uint32_t width, height, imageCount;
    std::vector<id<MTLTexture>> images;
};

struct AppXrSession {
    XrInstance instance;
    XrSystemId systemId;
    XrSession session;
    XrSpace localSpace;
    XrSpace viewSpace;
    SwapchainInfo swapchain;
    // XR_DXR_cursor_depth v2 (ADR-046 3a): DISPLAYXR_CURSOR_DEPTH_SOURCE=layer
    // submits depth (XR_KHR_composition_layer_depth) and lets the runtime
    // find the nearest content under the cursor, instead of the hit test.
    bool cursorDepthFromLayer = false;
    // XR_DXR_cursor_depth v7 (ADR-046 Amendment 3): DISPLAYXR_CURSOR_DEPTH_SOURCE=
    // measured shows a synthetic stereo PHOTO instead of the cube and lets the
    // runtime measure the disparity under the cursor (no hit test, no depth).
    bool cursorDepthMeasured = false;
    bool stereoPhoto = false; // the photo, with or without the measured source
    // XR_DXR_cursor_depth v3: DISPLAYXR_CURSOR_DEPTH_ANCHOR=hybrid|screen|world
    // chains XrCursorDepthOptionsDXR with that anchor mode. Unset: the struct
    // is not chained, and the runtime defaults to HYBRID.
    bool cursorDepthChainOptions = false;
    XrCursorDepthAnchorModeDXR cursorDepthAnchor =
        XR_CURSOR_DEPTH_ANCHOR_MODE_HYBRID_DXR;
    // XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B):
    // DISPLAYXR_CURSOR_DEPTH_DRAW=runtime (default) | app. Runtime: chain
    // XrCursorDepthDrawInfoDXR and let the runtime draw the cursor; hide the
    // OS cursor exactly while XrCursorDepthDrawStateDXR::willDraw. App: draw
    // the crosshair ourselves from the placement (v1-v4 behaviour).
    bool cursorDepthRuntimeDraw = false;
    // XR_DXR_cursor_depth v9 (ADR-046 Amendment 5): DISPLAYXR_CURSOR_DEPTH_RANGE=
    // both chains XrCursorDepthRangeDXR(BOTH) on the hint. Unset or "front":
    // the struct is not chained, and the runtime keeps the cursor in front.
    bool cursorDepthRangeBoth = false;
    // DISPLAYXR_CURSOR_DEPTH_SPRITE=custom: hand the runtime our own sprite
    // (a cyan ring with a dot) instead of its default look.
    bool cursorDepthCustomSprite = false;
    XrSwapchain cursorSpriteSwapchain = XR_NULL_HANDLE;
    SwapchainInfo depthSwapchain = {};
    XrViewConfigurationType viewConfigType;
    std::vector<XrViewConfigurationView> configViews;
    XrSessionState sessionState;
    bool sessionRunning;
    bool exitRequested;
    bool hasCocoaWindowBinding;

    // XR_DXR_display_info
    bool hasDisplayInfoExt;
    float displayWidthM;
    float displayHeightM;
    float nominalViewerX, nominalViewerY, nominalViewerZ;
    uint32_t displayPixelWidth, displayPixelHeight;
    float recommendedViewScaleX, recommendedViewScaleY;
    // v16 XrDisplayDesktopPositionDXR — 3D panel top-left in virtual-desktop
    // pixels (top-down, origin = primary top-left); (0,0) = primary/unknown.
    int32_t displayScreenLeft, displayScreenTop;
    PFN_xrRequestDisplayModeDXR pfnRequestDisplayModeEXT;
    PFN_xrRequestDisplayRenderingModeDXR pfnRequestDisplayRenderingModeEXT;
    PFN_xrEnumerateDisplayRenderingModesDXR pfnEnumerateDisplayRenderingModesEXT;

    // XR_DXR_atlas_capture (W6 of #396): runtime-owned 'I'-key atlas capture.
    bool hasAtlasCaptureExt = false;
    bool hasViewRigExt = false;  // XR_DXR_view_rig (#396 W7)
    uint32_t viewRigSpecVersion = 0; // spec 6: XrViewRigFollowDXR (DXR_VIEW_RIG_FOLLOW=1)
    bool hasCursorDepthExt = false; // XR_DXR_cursor_depth (ADR-046)
    uint32_t cursorDepthSpecVersion = 0;
    bool hasLayerDepthExt = false;  // XR_KHR_composition_layer_depth
    PFN_xrCaptureAtlasDXR pfnCaptureAtlasEXT = nullptr;

    // XR_DXR_local_3d_zone (#439 Phase 3, cases 2/3/4)
    bool hasLocal3DZoneExt = false;
    PFN_xrCreateLocal3DZoneMaskDXR pfnCreateLocal3DZoneMaskEXT = nullptr;
    PFN_xrSetLocal3DZoneFromRectsDXR pfnSetLocal3DZoneFromRectsEXT = nullptr;
    PFN_xrSubmitLocal3DZoneDXR pfnSubmitLocal3DZoneEXT = nullptr;
    PFN_xrDestroyLocal3DZoneMaskDXR pfnDestroyLocal3DZoneMaskEXT = nullptr;
    XrLocal3DZoneMaskDXR local3DZoneMask = XR_NULL_HANDLE;

    // Enumerated rendering mode info. currentModeIndex is initialized to mode 1
    // as a fallback for runtimes that don't expose isActive; v13+ runtimes
    // replace it via the enumerate step (initial-mode-sync, #234/#239).
    uint32_t currentModeIndex = 1;
    uint32_t renderingModeCount;
    char renderingModeNames[8][XR_MAX_SYSTEM_NAME_SIZE];
    uint32_t renderingModeViewCounts[8] = {};
    uint32_t renderingModeTileColumns[8] = {};
    uint32_t renderingModeTileRows[8] = {};
    float renderingModeScaleX[8] = {};
    float renderingModeScaleY[8] = {};
    bool renderingModeDisplay3D[8] = {};
    bool renderingModeIsRequestable[8] = {};  // v13: false when workspace-locked

    // Eye tracking
    float eyePositions[8][3] = {};  // [view][x,y,z] — raw per-eye positions in display space
    uint32_t eyeCount = 0;          // Number of valid eye positions
    bool isEyeTracking = true;
    uint32_t supportedEyeTrackingModes = 0;
    uint32_t activeEyeTrackingMode = 0; // XrEyeTrackingModeDXR, from the per-frame chain
    PFN_xrRequestEyeTrackingModeDXR pfnRequestEyeTrackingModeEXT = nullptr;

    char systemName[XR_MAX_SYSTEM_NAME_SIZE];
};

// ============================================================================
// OpenXR initialization
// ============================================================================

static bool InitializeOpenXR(AppXrSession &app)
{
    uint32_t extCount = 0;
    xrEnumerateInstanceExtensionProperties(nullptr, 0, &extCount, nullptr);
    std::vector<XrExtensionProperties> exts(extCount, {XR_TYPE_EXTENSION_PROPERTIES, nullptr, "", 0});
    xrEnumerateInstanceExtensionProperties(nullptr, extCount, &extCount, exts.data());

    bool hasMetalEnable = false;
    app.hasCocoaWindowBinding = false;
    app.hasDisplayInfoExt = false;

    LOG_INFO("Available OpenXR extensions:");
    for (auto &e : exts) {
        LOG_INFO("  %s v%u", e.extensionName, e.extensionVersion);
        if (strcmp(e.extensionName, XR_KHR_METAL_ENABLE_EXTENSION_NAME) == 0)
            hasMetalEnable = true;
        if (strcmp(e.extensionName, XR_DXR_COCOA_WINDOW_BINDING_EXTENSION_NAME) == 0)
            app.hasCocoaWindowBinding = true;
        if (strcmp(e.extensionName, XR_DXR_DISPLAY_INFO_EXTENSION_NAME) == 0)
            app.hasDisplayInfoExt = true;
        if (strcmp(e.extensionName, XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME) == 0)
            app.hasAtlasCaptureExt = true;
        if (strcmp(e.extensionName, XR_DXR_LOCAL_3D_ZONE_EXTENSION_NAME) == 0)
            app.hasLocal3DZoneExt = true;
        if (strcmp(e.extensionName, XR_DXR_MCP_TOOLS_EXTENSION_NAME) == 0)
            g_hasMcpToolsExt = true;
        if (strcmp(e.extensionName, XR_DXR_VIEW_RIG_EXTENSION_NAME) == 0) {
            app.hasViewRigExt = true;
            app.viewRigSpecVersion = e.extensionVersion;
        }
        if (strcmp(e.extensionName, XR_DXR_CURSOR_DEPTH_EXTENSION_NAME) == 0) {
            app.hasCursorDepthExt = true;
            app.cursorDepthSpecVersion = e.extensionVersion;
        }
        if (strcmp(e.extensionName, XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME) == 0)
            app.hasLayerDepthExt = true;
        if (strcmp(e.extensionName, XR_EXT_HAND_TRACKING_EXTENSION_NAME) == 0)
            g_hasHandTrackingExt = true;
        if (g_stylusMode && strcmp(e.extensionName, XR_LOGITECH_MX_INK_STYLUS_INTERACTION_EXTENSION_NAME) == 0)
            g_hasMxInkExt = true;
    }

    if (!hasMetalEnable) {
        LOG_ERROR("Runtime does not support XR_KHR_metal_enable");
        return false;
    }
    if (!app.hasCocoaWindowBinding) {
        LOG_WARN("Runtime does not support XR_DXR_cocoa_window_binding — will create own window");
    }
    LOG_INFO("XR_DXR_display_info: %s", app.hasDisplayInfoExt ? "available" : "not available");
    LOG_INFO("XR_DXR_atlas_capture: %s", app.hasAtlasCaptureExt ? "available" : "not available");
    LOG_INFO("XR_DXR_view_rig: %s", app.hasViewRigExt ? "AVAILABLE" : "NOT FOUND");

    // Enable extensions
    std::vector<const char *> enabledExts = {XR_KHR_METAL_ENABLE_EXTENSION_NAME};
    if (app.hasCocoaWindowBinding) {
        enabledExts.push_back(XR_DXR_COCOA_WINDOW_BINDING_EXTENSION_NAME);
    }
    if (app.hasDisplayInfoExt) {
        enabledExts.push_back(XR_DXR_DISPLAY_INFO_EXTENSION_NAME);
    }
    if (app.hasAtlasCaptureExt) {
        enabledExts.push_back(XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME);
    }
    if (app.hasLocal3DZoneExt) {
        enabledExts.push_back(XR_DXR_LOCAL_3D_ZONE_EXTENSION_NAME);
    }
    if (g_hasMcpToolsExt) {
        enabledExts.push_back(XR_DXR_MCP_TOOLS_EXTENSION_NAME);
    }
    if (app.hasViewRigExt) {
        enabledExts.push_back(XR_DXR_VIEW_RIG_EXTENSION_NAME);
    }
    if (g_hasHandTrackingExt) {
        enabledExts.push_back(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
    }
    if (g_hasMxInkExt) {
        enabledExts.push_back(XR_LOGITECH_MX_INK_STYLUS_INTERACTION_EXTENSION_NAME);
    }
    if (g_stylusMode) {
        LOG_INFO("XR_LOGITECH_mx_ink_stylus_interaction: %s", g_hasMxInkExt ? "ENABLED" : "NOT FOUND");
    }
    if (app.hasCursorDepthExt) {
        const char *opt = getenv("DISPLAYXR_CURSOR_DEPTH");
        if (opt != nullptr && strcmp(opt, "0") == 0) {
            app.hasCursorDepthExt = false; // opted out: the runtime does no cursor work
        } else {
            enabledExts.push_back(XR_DXR_CURSOR_DEPTH_EXTENSION_NAME);
        }
    }
    LOG_INFO("XR_DXR_cursor_depth: %s", app.hasCursorDepthExt ? "ENABLED" : "off");
    if (app.hasCursorDepthExt) {
        // Opt-in (ADR-046 3a): submit depth and let the runtime find the
        // nearest point. Needs spec v2 + XR_KHR_composition_layer_depth.
        const char *src = getenv("DISPLAYXR_CURSOR_DEPTH_SOURCE");
        if (src != nullptr && strcmp(src, "layer") == 0) {
            if (app.cursorDepthSpecVersion >= 2 && app.hasLayerDepthExt) {
                app.cursorDepthFromLayer = true;
                enabledExts.push_back(XR_KHR_COMPOSITION_LAYER_DEPTH_EXTENSION_NAME);
            } else {
                LOG_WARN("DISPLAYXR_CURSOR_DEPTH_SOURCE=layer needs XR_DXR_cursor_depth v2 (have v%u) and "
                         "XR_KHR_composition_layer_depth (%s) - keeping the app hit test",
                         app.cursorDepthSpecVersion, app.hasLayerDepthExt ? "present" : "absent");
            }
        }
        if (src != nullptr && strcmp(src, "measured") == 0) {
            if (app.cursorDepthSpecVersion >= 7) {
                app.cursorDepthMeasured = true;
            } else {
                LOG_WARN("DISPLAYXR_CURSOR_DEPTH_SOURCE=measured needs XR_DXR_cursor_depth v7 (have v%u) - "
                         "keeping the app hit test",
                         app.cursorDepthSpecVersion);
            }
        }
        LOG_INFO("XR_DXR_cursor_depth source: %s",
                 app.cursorDepthFromLayer   ? "SUBMITTED DEPTH (runtime reads it)"
                 : app.cursorDepthMeasured ? "MEASURED DISPARITY (runtime block-matches the views)"
                                           : "app hit test");

        // Opt-in (spec v9, ADR-046 Amendment 5): the cursor may also follow
        // content behind the glass. An older runtime would ignore the struct,
        // so say so instead of silently testing FRONT_ONLY.
        const char *range = getenv("DISPLAYXR_CURSOR_DEPTH_RANGE");
        if (range != nullptr && strcmp(range, "both") == 0) {
            if (app.cursorDepthSpecVersion >= 9) {
                app.cursorDepthRangeBoth = true;
            } else {
                LOG_WARN("DISPLAYXR_CURSOR_DEPTH_RANGE=both needs XR_DXR_cursor_depth v9 (have v%u) - "
                         "the cursor stays in front of the glass",
                         app.cursorDepthSpecVersion);
            }
        } else if (range != nullptr && range[0] != '\0' && strcmp(range, "front") != 0) {
            LOG_WARN("DISPLAYXR_CURSOR_DEPTH_RANGE=%s: expected front|both - using front", range);
        }
        LOG_INFO("XR_DXR_cursor_depth range: %s",
                 app.cursorDepthRangeBoth ? "BOTH (in front of and behind the glass)" : "FRONT_ONLY (default)");

        // Opt-in (spec v3): pick the anchor mode explicitly.
        const char *anchor = getenv("DISPLAYXR_CURSOR_DEPTH_ANCHOR");
        if (anchor != nullptr && anchor[0] != '\0') {
            bool known = true;
            if (strcmp(anchor, "hybrid") == 0) {
                app.cursorDepthAnchor = XR_CURSOR_DEPTH_ANCHOR_MODE_HYBRID_DXR;
            } else if (strcmp(anchor, "screen") == 0) {
                app.cursorDepthAnchor = XR_CURSOR_DEPTH_ANCHOR_MODE_SCREEN_DXR;
            } else if (strcmp(anchor, "world") == 0) {
                app.cursorDepthAnchor = XR_CURSOR_DEPTH_ANCHOR_MODE_WORLD_DXR;
            } else {
                known = false;
                LOG_WARN("DISPLAYXR_CURSOR_DEPTH_ANCHOR=%s: expected "
                         "hybrid|screen|world - not chaining options",
                         anchor);
            }
            if (known && app.cursorDepthSpecVersion < 3) {
                LOG_WARN("DISPLAYXR_CURSOR_DEPTH_ANCHOR needs "
                         "XR_DXR_cursor_depth v3 (have v%u) - ignored",
                         app.cursorDepthSpecVersion);
            } else if (known) {
                app.cursorDepthChainOptions = true;
            }
        }
        LOG_INFO(
            "XR_DXR_cursor_depth anchor: %s",
            !app.cursorDepthChainOptions
                ? "runtime default (options not chained)"
            : app.cursorDepthAnchor == XR_CURSOR_DEPTH_ANCHOR_MODE_SCREEN_DXR
                ? "SCREEN"
            : app.cursorDepthAnchor == XR_CURSOR_DEPTH_ANCHOR_MODE_WORLD_DXR
                ? "WORLD"
                : "HYBRID");

        // Spec v5: who draws the cursor. Default: the runtime.
        const char *drawWho = getenv("DISPLAYXR_CURSOR_DEPTH_DRAW");
        const bool wantApp = drawWho != nullptr && strcmp(drawWho, "app") == 0;
        if (!wantApp && app.cursorDepthSpecVersion >= 5) {
            app.cursorDepthRuntimeDraw = true;
            const char *sprite = getenv("DISPLAYXR_CURSOR_DEPTH_SPRITE");
            app.cursorDepthCustomSprite = sprite != nullptr && strcmp(sprite, "custom") == 0;
        } else if (!wantApp) {
            LOG_WARN("XR_DXR_cursor_depth v%u has no runtime-drawn cursor (needs v5) - drawing it ourselves",
                     app.cursorDepthSpecVersion);
        }
        LOG_INFO("XR_DXR_cursor_depth draw: %s",
                 !app.cursorDepthRuntimeDraw ? "APP (crosshair from the placement)"
                 : app.cursorDepthCustomSprite ? "RUNTIME, custom sprite (cyan ring)"
                                               : "RUNTIME, default look");
    }

    XrInstanceCreateInfo createInfo = {XR_TYPE_INSTANCE_CREATE_INFO};
    strncpy(createInfo.applicationInfo.applicationName, "MetalCubeExtOpenXR",
            XR_MAX_APPLICATION_NAME_SIZE);
    createInfo.applicationInfo.applicationVersion = 1;
    createInfo.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
    createInfo.enabledExtensionCount = (uint32_t)enabledExts.size();
    createInfo.enabledExtensionNames = enabledExts.data();

    XR_CHECK(xrCreateInstance(&createInfo, &app.instance));
    LOG_INFO("OpenXR instance created");
    LOG_INFO("XR_DXR_cocoa_window_binding: %s", app.hasCocoaWindowBinding ? "enabled" : "not available");

    // Get system
    XrSystemGetInfo sysInfo = {XR_TYPE_SYSTEM_GET_INFO};
    sysInfo.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XR_CHECK(xrGetSystem(app.instance, &sysInfo, &app.systemId));
    LOG_INFO("Got system ID: %llu", (unsigned long long)app.systemId);

    // Get system name and display info
    {
        XrSystemProperties sysProps = {XR_TYPE_SYSTEM_PROPERTIES};
        XrDisplayInfoDXR displayInfo = {};
        displayInfo.type = XR_TYPE_DISPLAY_INFO_DXR;
        // INV-1.3: panel desktop position, so the window below opens on the
        // 3D panel instead of the primary monitor (spec v16, #715).
        XrDisplayDesktopPositionDXR desktopPos = {};
        desktopPos.type = XR_TYPE_DISPLAY_DESKTOP_POSITION_DXR;
        XrEyeTrackingModeCapabilitiesDXR eyeCaps = {};
        eyeCaps.type = (XrStructureType)XR_TYPE_EYE_TRACKING_MODE_CAPABILITIES_DXR;
        if (app.hasDisplayInfoExt) {
            sysProps.next = &displayInfo;
            displayInfo.next = &eyeCaps;
            eyeCaps.next = &desktopPos;
        }
        if (XR_SUCCEEDED(xrGetSystemProperties(app.instance, app.systemId, &sysProps))) {
            memcpy(app.systemName, sysProps.systemName, sizeof(app.systemName));
            LOG_INFO("System name: %s", app.systemName);
            if (app.hasDisplayInfoExt) {
                app.displayWidthM = displayInfo.displaySizeMeters.width;
                app.displayHeightM = displayInfo.displaySizeMeters.height;
                app.nominalViewerX = displayInfo.nominalViewerPositionInDisplaySpace.x;
                app.nominalViewerY = displayInfo.nominalViewerPositionInDisplaySpace.y;
                app.nominalViewerZ = displayInfo.nominalViewerPositionInDisplaySpace.z;
                app.displayPixelWidth = displayInfo.displayPixelWidth;
                app.displayPixelHeight = displayInfo.displayPixelHeight;
                app.recommendedViewScaleX = displayInfo.recommendedViewScaleX;
                app.recommendedViewScaleY = displayInfo.recommendedViewScaleY;
                app.displayScreenLeft = desktopPos.left;
                app.displayScreenTop = desktopPos.top;
                app.supportedEyeTrackingModes = (uint32_t)eyeCaps.supportedModes;
                LOG_INFO("Eye tracking: supported=0x%x, default=%u", app.supportedEyeTrackingModes,
                         (uint32_t)eyeCaps.defaultMode);
                LOG_INFO("Display desktop position: (%d, %d)", app.displayScreenLeft, app.displayScreenTop);
                LOG_INFO("Display pixels: %ux%u", app.displayPixelWidth, app.displayPixelHeight);
                LOG_INFO("Display info: %.3fx%.3f m, scale=%.2fx%.2f, nominal=(%.3f,%.3f,%.3f)",
                    app.displayWidthM, app.displayHeightM,
                    app.recommendedViewScaleX, app.recommendedViewScaleY,
                    app.nominalViewerX, app.nominalViewerY, app.nominalViewerZ);
            }
        }
        // Load display extension function pointers
        if (app.hasDisplayInfoExt) {
            xrGetInstanceProcAddr(app.instance, "xrRequestDisplayModeDXR",
                (PFN_xrVoidFunction*)&app.pfnRequestDisplayModeEXT);
            xrGetInstanceProcAddr(app.instance, "xrRequestDisplayRenderingModeDXR",
                (PFN_xrVoidFunction*)&app.pfnRequestDisplayRenderingModeEXT);
            xrGetInstanceProcAddr(app.instance, "xrEnumerateDisplayRenderingModesDXR",
                (PFN_xrVoidFunction*)&app.pfnEnumerateDisplayRenderingModesEXT);
            if (app.supportedEyeTrackingModes != 0) {
                xrGetInstanceProcAddr(app.instance, "xrRequestEyeTrackingModeDXR",
                    (PFN_xrVoidFunction*)&app.pfnRequestEyeTrackingModeEXT);
            }
        }
        if (app.hasAtlasCaptureExt) {
            xrGetInstanceProcAddr(app.instance, "xrCaptureAtlasDXR",
                (PFN_xrVoidFunction*)&app.pfnCaptureAtlasEXT);
            LOG_INFO("xrCaptureAtlasDXR: %s", app.pfnCaptureAtlasEXT ? "resolved" : "NULL");
        }
        if (app.hasLocal3DZoneExt) {
            xrGetInstanceProcAddr(app.instance, "xrCreateLocal3DZoneMaskDXR",
                (PFN_xrVoidFunction*)&app.pfnCreateLocal3DZoneMaskEXT);
            xrGetInstanceProcAddr(app.instance, "xrSetLocal3DZoneFromRectsDXR",
                (PFN_xrVoidFunction*)&app.pfnSetLocal3DZoneFromRectsEXT);
            xrGetInstanceProcAddr(app.instance, "xrSubmitLocal3DZoneDXR",
                (PFN_xrVoidFunction*)&app.pfnSubmitLocal3DZoneEXT);
            xrGetInstanceProcAddr(app.instance, "xrDestroyLocal3DZoneMaskDXR",
                (PFN_xrVoidFunction*)&app.pfnDestroyLocal3DZoneMaskEXT);
        }
    }

    // Enumerate view configs
    // #1486: this app derives its per-frame view count from the ACTIVE DXR
    // rendering mode, so it must run on the view configuration that reports the
    // device MAX (4 on sim_display Quad). PRIMARY_STEREO now reports exactly 2
    // and xrEndFrame rejects viewCount > 2 under it. Falls back to
    // PRIMARY_STEREO on a runtime that doesn't enumerate the DXR type.
    app.viewConfigType = DxrSelectViewConfigType(app.instance, app.systemId);
    LOG_INFO("View configuration type: %s", DxrViewConfigTypeName(app.viewConfigType));
    uint32_t viewCount = 0;
    XR_CHECK(xrEnumerateViewConfigurationViews(app.instance, app.systemId, app.viewConfigType,
                                                0, &viewCount, nullptr));
    app.configViews.resize(viewCount);
    for (uint32_t i = 0; i < viewCount; i++) {
        app.configViews[i] = {XR_TYPE_VIEW_CONFIGURATION_VIEW};
    }
    XR_CHECK(xrEnumerateViewConfigurationViews(app.instance, app.systemId, app.viewConfigType,
                                                viewCount, &viewCount, app.configViews.data()));
    LOG_INFO("View configuration: %u views", viewCount);
    for (uint32_t i = 0; i < viewCount; i++) {
        LOG_INFO("  View %u: recommended %ux%u", i,
                 app.configViews[i].recommendedImageRectWidth,
                 app.configViews[i].recommendedImageRectHeight);
    }

    return true;
}

static bool GetMetalGraphicsRequirements(AppXrSession &app)
{
    PFN_xrGetMetalGraphicsRequirementsKHR xrGetMetalGraphicsRequirementsKHR = nullptr;
    XR_CHECK(xrGetInstanceProcAddr(app.instance, "xrGetMetalGraphicsRequirementsKHR",
                                    (PFN_xrVoidFunction *)&xrGetMetalGraphicsRequirementsKHR));

    XrGraphicsRequirementsMetalKHR reqs = {XR_TYPE_GRAPHICS_REQUIREMENTS_METAL_KHR};
    XR_CHECK(xrGetMetalGraphicsRequirementsKHR(app.instance, app.systemId, &reqs));

    LOG_INFO("Metal graphics requirements: metalDevice=%p", reqs.metalDevice);
    return true;
}

//! (Re)read the runtime's rendering-mode table into the renderingMode* arrays
//! and the active index. Called after xrCreateSession and again on
//! XrEventDataRenderingModeChangedDXR and XrEventDataRenderingModeTableChangedDXR
//! (XR_DXR_display_info v27, ADR-066 C1): a live 3D-mode change re-describes
//! slot 1 (view count, tiles, scale, hardwareDisplay3D) under an unchanged
//! index, and the frame loop reads its tiling from these arrays (#2852).
static void EnumerateRenderingModes(AppXrSession &app)
{
    app.renderingModeCount = 0;
    if (app.pfnEnumerateDisplayRenderingModesEXT && app.session != XR_NULL_HANDLE) {
        uint32_t modeCount = 0;
        XrResult enumRes = app.pfnEnumerateDisplayRenderingModesEXT(app.session, 0, &modeCount, nullptr);
        if (XR_SUCCEEDED(enumRes) && modeCount > 0) {
            std::vector<XrDisplayRenderingModeInfoDXR> modes(modeCount);
            for (uint32_t i = 0; i < modeCount; i++) {
                modes[i].type = XR_TYPE_DISPLAY_RENDERING_MODE_INFO_DXR;
                modes[i].next = nullptr;
            }
            enumRes = app.pfnEnumerateDisplayRenderingModesEXT(app.session, modeCount, &modeCount, modes.data());
            if (XR_SUCCEEDED(enumRes)) {
                app.renderingModeCount = modeCount > 8 ? 8 : modeCount;
                LOG_INFO("Display rendering modes (%u):", modeCount);
                for (uint32_t i = 0; i < app.renderingModeCount; i++) {
                    strncpy(app.renderingModeNames[i], modes[i].modeName, XR_MAX_SYSTEM_NAME_SIZE - 1);
                    app.renderingModeNames[i][XR_MAX_SYSTEM_NAME_SIZE - 1] = '\0';
                    app.renderingModeViewCounts[i] = modes[i].viewCount;
                    app.renderingModeTileColumns[i] = modes[i].tileColumns;
                    app.renderingModeTileRows[i] = modes[i].tileRows;
                    app.renderingModeScaleX[i] = modes[i].viewScaleX;
                    app.renderingModeScaleY[i] = modes[i].viewScaleY;
                    app.renderingModeDisplay3D[i] = modes[i].hardwareDisplay3D ? true : false;
                    app.renderingModeIsRequestable[i] = modes[i].isRequestable ? true : false;
                    // v13 initial-mode-sync: trust runtime-reported active mode.
                    if (modes[i].isActive) {
                        app.currentModeIndex = modes[i].modeIndex;
                    }
                    LOG_INFO("  [%u] %s (views=%u, tiles=%ux%u, scale=%.2fx%.2f, 3D=%s)",
                        modes[i].modeIndex, modes[i].modeName,
                        modes[i].viewCount, modes[i].tileColumns, modes[i].tileRows,
                        modes[i].viewScaleX, modes[i].viewScaleY,
                        modes[i].hardwareDisplay3D ? "yes" : "no");
                }
                g_input.renderingModeCount = app.renderingModeCount;
            }
        }
    }
}

static bool CreateSession(AppXrSession &app, MetalRenderer &r)
{
    LOG_INFO("Creating OpenXR session with Metal binding + cocoa_window_binding...");

    XrGraphicsBindingMetalKHR metalBinding = {XR_TYPE_GRAPHICS_BINDING_METAL_KHR};
    metalBinding.commandQueue = (__bridge void *)r.commandQueue;

    // Chain the cocoa window binding extension — pass our NSView to the runtime
    XrCocoaWindowBindingCreateInfoDXR cocoaBinding = {};
    cocoaBinding.type = XR_TYPE_COCOA_WINDOW_BINDING_CREATE_INFO_DXR;
    cocoaBinding.next = nullptr;
    cocoaBinding.viewHandle = (__bridge void *)g_metalView;

    // Optional transparent-background mode (spec v5).
    {
        const char *e = getenv("DISPLAYXR_TRANSPARENT_BG");
        if (e != nullptr && *e != '\0' && *e != '0') {
            cocoaBinding.transparentBackgroundEnabled = XR_TRUE;
            // Make our app-owned NSWindow non-opaque too — the runtime only
            // configures the CAMetalLayer it presents into for app-provided
            // views; the NSWindow alpha is the app's responsibility.
            if (g_metalView != nil && g_metalView.window != nil) {
                [g_metalView.window setOpaque:NO];
                [g_metalView.window setBackgroundColor:[NSColor clearColor]];
            }
            LOG_INFO("Transparent background ENABLED (DISPLAYXR_TRANSPARENT_BG=1)");
        }
    }

    // ADR-050 test knob: DXR_TEST_PLACEMENT_APP_OWNED=1 keeps AppKit's native
    // window drag / resize (opts out of the runtime-owned placement, spec v8).
    XrCocoaWindowPlacementInfoDXR placementInfo = {};
    placementInfo.type = XR_TYPE_COCOA_WINDOW_PLACEMENT_INFO_DXR;
    {
        const char *e = getenv("DXR_TEST_PLACEMENT_APP_OWNED");
        if (e != nullptr && e[0] == '1') {
            placementInfo.flags = XR_COCOA_WINDOW_PLACEMENT_APP_OWNED_BIT_DXR;
            cocoaBinding.next = &placementInfo;
            LOG_INFO("DXR_TEST_PLACEMENT_APP_OWNED=1: chaining XrCocoaWindowPlacementInfoDXR (APP_OWNED)");
        }
    }

    if (app.hasCocoaWindowBinding) {
        metalBinding.next = &cocoaBinding;
        LOG_INFO("Chaining XR_DXR_cocoa_window_binding with NSView %p", cocoaBinding.viewHandle);
    }

    XrSessionCreateInfo sessionInfo = {XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = &metalBinding;
    sessionInfo.systemId = app.systemId;

    XR_CHECK(xrCreateSession(app.instance, &sessionInfo, &app.session));
    LOG_INFO("Session created%s", app.hasCocoaWindowBinding ? " (with external window)" : "");

    // #823 actions mode: set up the action set + bindings right after
    // session creation (must precede xrAttachSessionActionSets-dependent
    // sync in the frame loop). Failure downgrades to the plain cube.
    if (g_actionsMode && !SetupActions(app.instance, app.session)) {
        LOG_ERROR("actions: setup failed — continuing without actions mode");
        g_actionsMode = false;
    }

    // Stylus mode: bind the MX Ink profile (and attach the --actions set with
    // it, if any). Failure downgrades to the plain cube.
    if (g_stylusMode) {
        LOG_INFO("Stylus mode ENABLED (--stylus): logitech/mx_ink_stylus_logitech tip + aim + force + haptic");
        if (!SetupStylus(app.instance, app.session, g_actionsMode ? g_actions.actionSet : XR_NULL_HANDLE)) {
            LOG_ERROR("stylus: setup failed - continuing without stylus mode");
            g_stylusMode = false;
            if (g_actionsMode) {
                // Its attach was deferred to the stylus set; do it alone now.
                XrSessionActionSetsAttachInfo attach = {XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
                attach.countActionSets = 1;
                attach.actionSets = &g_actions.actionSet;
                if (XR_FAILED(xrAttachSessionActionSets(app.session, &attach)) ||
                    !CreateActionsSpaces(app.session)) {
                    LOG_ERROR("actions: late attach failed - continuing without actions mode");
                    g_actionsMode = false;
                }
            }
        }
    }

    // #825 hands mode: create the hand trackers right after session
    // creation. Failure downgrades to the plain cube.
    if (g_handsMode && !SetupHands(app.instance, app.systemId, app.session)) {
        LOG_ERROR("hands: setup failed — continuing without hands mode");
        g_handsMode = false;
    }

    // XR_DXR_mcp_tools: declare identity + register agent tools. The appId
    // MUST match `id` in displayxr/cube_handle_metal_macos.displayxr.json
    // (INV-10.1). Failure is non-fatal by design — the MCP capability gate
    // may simply be off on this machine.
    if (g_hasMcpToolsExt) {
        xrGetInstanceProcAddr(app.instance, "xrSetMCPAppInfoDXR",
                              (PFN_xrVoidFunction *)&g_pfnSetMCPAppInfo);
        xrGetInstanceProcAddr(app.instance, "xrRegisterMCPToolDXR",
                              (PFN_xrVoidFunction *)&g_pfnRegisterMCPTool);
        xrGetInstanceProcAddr(app.instance, "xrGetMCPToolCallArgsDXR",
                              (PFN_xrVoidFunction *)&g_pfnGetMCPToolCallArgs);
        xrGetInstanceProcAddr(app.instance, "xrSubmitMCPToolResultDXR",
                              (PFN_xrVoidFunction *)&g_pfnSubmitMCPToolResult);
        if (g_pfnSetMCPAppInfo && g_pfnRegisterMCPTool && g_pfnSubmitMCPToolResult) {
            XrMCPAppInfoDXR mcpAppInfo = {XR_TYPE_MCP_APP_INFO_DXR};
            strncpy(mcpAppInfo.appId, "cube-metal", sizeof(mcpAppInfo.appId) - 1);
            XrResult ar = g_pfnSetMCPAppInfo(app.session, &mcpAppInfo);

            XrMCPToolInfoDXR setSpin = {XR_TYPE_MCP_TOOL_INFO_DXR};
            setSpin.name = "set_spin";
            setSpin.description =
                "Set the cube's spin speed. Takes effect immediately; the change is "
                "visually verifiable via capture_frame. Returns the applied speed.";
            setSpin.inputSchemaJson =
                "{\"type\":\"object\",\"properties\":{\"speed_rad_per_sec\":{\"type\":\"number\","
                "\"minimum\":0,\"maximum\":10,\"description\":\"Spin speed in radians/second; "
                "0 freezes the cube. Default at launch is 0.5.\"}},"
                "\"required\":[\"speed_rad_per_sec\"]}";
            XrResult tr1 = g_pfnRegisterMCPTool(app.session, &setSpin);

            XrMCPToolInfoDXR getStatus = {XR_TYPE_MCP_TOOL_INFO_DXR};
            getStatus.name = "get_status";
            getStatus.description =
                "Read the cube app's live state: spin speed (rad/s), whether the XR "
                "session is running, and the active rendering-mode index.";
            getStatus.inputSchemaJson = "{\"type\":\"object\"}";
            XrResult tr2 = g_pfnRegisterMCPTool(app.session, &getStatus);

            LOG_INFO("XR_DXR_mcp_tools: appId=%d set_spin=%d get_status=%d", ar, tr1, tr2);
        }
    }

    // Enumerate available rendering modes (re-read on a live table change)
    EnumerateRenderingModes(app);

    app.sessionState = XR_SESSION_STATE_UNKNOWN;
    app.sessionRunning = false;
    app.exitRequested = false;
    return true;
}

static bool CreateSpaces(AppXrSession &app)
{
    XrReferenceSpaceCreateInfo spaceInfo = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    spaceInfo.poseInReferenceSpace = {{0,0,0,1}, {0,0,0}};
    XR_CHECK(xrCreateReferenceSpace(app.session, &spaceInfo, &app.localSpace));

    spaceInfo.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    XR_CHECK(xrCreateReferenceSpace(app.session, &spaceInfo, &app.viewSpace));

    LOG_INFO("Reference spaces created");
    return true;
}

// ============================================================================
// Colour swapchain (ADR-044 / INV-4.6)
// ============================================================================
//
// This app authors DISPLAY-REFERRED colour: its shaders, clears and textures
// produce the bytes it wants on screen. A swapchain's format says what its
// bytes mean, and the runtime believes it: UNORM holds LINEAR values (which a
// format-honest compositor encodes once more — washed out), `_SRGB` holds
// encoded ones. So the app requests BGRA8Unorm_sRGB and renders through a
// BGRA8Unorm VIEW of the same storage: the pipelines keep their BGRA8Unorm
// attachments and the authored bytes land unconverted (ADR-044 §2, "display-
// referred bytes moved without conversion"). No shader or clear-colour change.
//
// DXR_SWAPCHAIN_ENCODING=unorm reproduces the old UNORM request (A/B: it
// washes out on runtime >= the Metal format-honest change, unless
// DXR_COLOR_LEGACY_UNORM_ENCODED=1 is also set).
static int64_t ChooseAppColorFormat(const std::vector<int64_t> &formats)
{
    const char *enc = getenv("DXR_SWAPCHAIN_ENCODING");
    const bool forceUnorm = enc != nullptr && strcasecmp(enc, "unorm") == 0;
    const int64_t preferred[] = {
        forceUnorm ? (int64_t)MTLPixelFormatBGRA8Unorm : (int64_t)MTLPixelFormatBGRA8Unorm_sRGB,
        forceUnorm ? (int64_t)MTLPixelFormatBGRA8Unorm_sRGB : (int64_t)MTLPixelFormatBGRA8Unorm,
    };
    for (int64_t p : preferred) {
        for (int64_t f : formats) {
            if (f == p) {
                return f;
            }
        }
    }
    return formats.empty() ? 0 : formats[0];
}

// The texture the app RENDERS into for swapchain image @p tex: a BGRA8Unorm
// view of an `_SRGB` image (raw bytes, no encode on write), else the image.
static id<MTLTexture> AppRenderTarget(id<MTLTexture> tex)
{
    if (tex != nil && tex.pixelFormat == MTLPixelFormatBGRA8Unorm_sRGB) {
        id<MTLTexture> view = [tex newTextureViewWithPixelFormat:MTLPixelFormatBGRA8Unorm];
        if (view != nil) {
            return view;
        }
    }
    return tex;
}

// ============================================================================
// XR_DXR_cursor_depth v7 (ADR-046 Amendment 3) test content: a synthetic
// STEREO PHOTO (test_apps/common/stereo_photo_test.h) in place of the cube -
// stereo content with no depth, which is what the measured-disparity source is
// for. DISPLAYXR_CURSOR_DEPTH_SOURCE=measured selects it (and the source);
// DISPLAYXR_STEREO_PHOTO=1 shows it without the cursor source (a cost
// baseline); DISPLAYXR_STEREO_PHOTO_ANIMATE=1 pans it a pixel per frame (a
// playing video: every frame is a new measurement).
// ============================================================================

struct StereoPhoto
{
    uint32_t w = 0, h = 0, pad = 32;
    int eyes = 0;
    std::vector<id<MTLTexture>> tex; // (w + pad) x h each, BGRA8Unorm
};
static StereoPhoto g_stereoPhoto;

static void EnsureStereoPhoto(id<MTLDevice> dev, uint32_t w, uint32_t h, int eyes)
{
    StereoPhoto &sp = g_stereoPhoto;
    if (sp.w == w && sp.h == h && sp.eyes == eyes && (int)sp.tex.size() == eyes) return;
    sp.tex.clear();
    sp.w = w;
    sp.h = h;
    sp.eyes = eyes;
    const uint32_t tw = w + sp.pad;
    std::vector<uint8_t> px;
    for (int e = 0; e < eyes; e++) {
        dxr_test::PhotoFill(e, eyes, w, tw, h, true, px);
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:tw
                                                                                    height:h
                                                                                 mipmapped:NO];
        d.storageMode = MTLStorageModeManaged;
        d.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> t = [dev newTextureWithDescriptor:d];
        [t replaceRegion:MTLRegionMake2D(0, 0, tw, h) mipmapLevel:0 withBytes:px.data() bytesPerRow:tw * 4];
        sp.tex.push_back(t);
    }
    LOG_INFO("stereo photo: %d views of %ux%u (foreground +%.1f px crossed, ground %.1f px, stripes period %.0f px)",
             eyes, w, h, dxr_test::kPhotoForegroundD * w, dxr_test::kPhotoGroundD * w,
             fmaxf(6.0f, roundf(0.0125f * w)));
}

// Blit each view's photo into its tile of the swapchain image (instead of the cube).
static void BlitStereoPhoto(MetalRenderer &r, id<MTLTexture> target, const EyeRenderParams *eyes, int eyeCount,
                            uint32_t scroll)
{
    if (eyeCount < 1) return;
    EnsureStereoPhoto(r.device, eyes[0].width, eyes[0].height, eyeCount);
    id<MTLCommandBuffer> cb = [r.commandQueue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (int e = 0; e < eyeCount; e++) {
        const uint32_t w = eyes[e].width < g_stereoPhoto.w ? eyes[e].width : g_stereoPhoto.w;
        const uint32_t h = eyes[e].height < g_stereoPhoto.h ? eyes[e].height : g_stereoPhoto.h;
        [blit copyFromTexture:g_stereoPhoto.tex[e]
                  sourceSlice:0
                  sourceLevel:0
                 sourceOrigin:MTLOriginMake(scroll % g_stereoPhoto.pad, 0, 0)
                   sourceSize:MTLSizeMake(w, h, 1)
                    toTexture:target
             destinationSlice:0
             destinationLevel:0
            destinationOrigin:MTLOriginMake(eyes[e].viewportX, eyes[e].viewportY, 0)];
    }
    [blit endEncoding];
    [cb commit];
}

static bool CreateSwapchain(AppXrSession &app)
{
    // Size swapchain for the maximum atlas across all rendering modes.
    // Each mode's atlas is: (tileColumns * scaleX * displayW) × (tileRows * scaleY * displayH).
    uint32_t w = app.configViews[0].recommendedImageRectWidth * 2;  // fallback: stereo SBS
    uint32_t h = app.configViews[0].recommendedImageRectHeight;
    if (app.renderingModeCount > 0 && app.displayPixelWidth > 0 && app.displayPixelHeight > 0) {
        w = 0; h = 0;
        for (uint32_t i = 0; i < app.renderingModeCount; i++) {
            uint32_t mw = (uint32_t)(app.renderingModeTileColumns[i] * app.renderingModeScaleX[i] * app.displayPixelWidth);
            uint32_t mh = (uint32_t)(app.renderingModeTileRows[i] * app.renderingModeScaleY[i] * app.displayPixelHeight);
            if (mw > w) w = mw;
            if (mh > h) h = mh;
        }
    }
    // INV-4.2 / ADR-066 Amendment 2: size ONCE at the worst case the runtime
    // states (XrDisplayRenderingWorstCaseDXR covers every declared entry of
    // every screen), so a live 3D-mode switch or a move to another screen
    // retiles into this same swapchain. The start-up mode table above is the fallback
    // for a runtime that states none (display_info < v28).
    {
        const uint32_t startW = w, startH = h;
        XrDisplayRenderingWorstCaseDXR wc;
        if (DxrApplyRenderingWorstCase(app.instance, app.systemId, app.hasDisplayInfoExt ? 1 : 0, 0, &w, &h, &wc)) {
            LOG_INFO("Swapchain at the runtime's worst case: atlas %ux%u (view %ux%u, %u views) -> %ux%u "
                     "(the start-up mode table alone gave %ux%u)",
                     wc.maxAtlasWidthPixels, wc.maxAtlasHeightPixels, wc.maxViewWidthPixels,
                     wc.maxViewHeightPixels, wc.maxViewCount, w, h, startW, startH);
        } else {
            LOG_WARN("Runtime states no rendering worst case (XR_DXR_display_info < v28 or no display info): "
                     "swapchain %ux%u from the start-up mode table", w, h);
        }
    }

    uint32_t formatCount = 0;
    XR_CHECK(xrEnumerateSwapchainFormats(app.session, 0, &formatCount, nullptr));
    std::vector<int64_t> formats(formatCount);
    XR_CHECK(xrEnumerateSwapchainFormats(app.session, formatCount, &formatCount, formats.data()));

    LOG_INFO("Supported swapchain formats:");
    // ADR-044: the _SRGB sibling of the BGRA8 pipelines' format (see
    // ChooseAppColorFormat) — this app's bytes are display-referred.
    int64_t selectedFormat = ChooseAppColorFormat(formats);
    for (auto f : formats) {
        LOG_INFO("  format %lld%s", (long long)f, f == selectedFormat ? " (selected)" : "");
    }

    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sci.format = selectedFormat;
    sci.sampleCount = 1;
    sci.width = w;
    sci.height = h;
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;

    XR_CHECK(xrCreateSwapchain(app.session, &sci, &app.swapchain.swapchain));
    app.swapchain.format = selectedFormat;
    app.swapchain.width = w;
    app.swapchain.height = h;

    uint32_t imageCount = 0;
    XR_CHECK(xrEnumerateSwapchainImages(app.swapchain.swapchain, 0, &imageCount, nullptr));
    app.swapchain.imageCount = imageCount;

    std::vector<XrSwapchainImageMetalKHR> metalImages(imageCount, {XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR});
    XR_CHECK(xrEnumerateSwapchainImages(app.swapchain.swapchain, imageCount, &imageCount,
                                         (XrSwapchainImageBaseHeader *)metalImages.data()));

    app.swapchain.images.resize(imageCount);
    for (uint32_t i = 0; i < imageCount; i++) {
        app.swapchain.images[i] = AppRenderTarget((__bridge id<MTLTexture>)metalImages[i].texture);
        LOG_INFO("Swapchain image %u: MTLTexture %p (%lux%lu)",
                 i, metalImages[i].texture,
                 (unsigned long)app.swapchain.images[i].width,
                 (unsigned long)app.swapchain.images[i].height);
    }

    LOG_INFO("Swapchain created: %ux%u, %u images", w, h, imageCount);

    // XR_DXR_cursor_depth 3a: a matching depth swapchain the app renders its
    // depth into and submits via XrCompositionLayerDepthInfoKHR.
    if (app.cursorDepthFromLayer) {
        XrSwapchainCreateInfo dci = sci;
        dci.usageFlags = XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        dci.format = (int64_t)MTLPixelFormatDepth32Float;
        if (XR_FAILED(xrCreateSwapchain(app.session, &dci, &app.depthSwapchain.swapchain))) {
            LOG_WARN("Depth swapchain creation failed - falling back to the app hit test");
            app.cursorDepthFromLayer = false;
            return true;
        }
        uint32_t dCount = 0;
        XR_CHECK(xrEnumerateSwapchainImages(app.depthSwapchain.swapchain, 0, &dCount, nullptr));
        std::vector<XrSwapchainImageMetalKHR> dImages(dCount, {XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR});
        XR_CHECK(xrEnumerateSwapchainImages(app.depthSwapchain.swapchain, dCount, &dCount,
                                             (XrSwapchainImageBaseHeader *)dImages.data()));
        app.depthSwapchain.format = dci.format;
        app.depthSwapchain.width = w;
        app.depthSwapchain.height = h;
        app.depthSwapchain.imageCount = dCount;
        app.depthSwapchain.images.resize(dCount);
        for (uint32_t i = 0; i < dCount; i++)
            app.depthSwapchain.images[i] = (__bridge id<MTLTexture>)dImages[i].texture;
        LOG_INFO("Depth swapchain created: %ux%u, %u images (XR_DXR_cursor_depth source = layer)", w, h, dCount);
    }
    return true;
}

// ============================================================================
// #439 Phase 3 — Local2D panel swapchains (cases 2/3/4)
// ============================================================================

struct L2DPanel {
    XrSwapchain swapchain = XR_NULL_HANDLE;
    uint32_t w = 0, h = 0;
};
static L2DPanel g_panel1, g_panel2;
static XrRect2Di g_panel1Rect, g_panel2Rect;
// Prefer the _SRGB format for Local2D panels when the session advertises it
// (ADR-044 / INV-4.6): the CPU-authored bytes are display-referred, so a
// UNORM declaration would have a format-honest compositor encode them twice.
static int64_t PickPanelFormat(XrSession session)
{
    uint32_t n = 0;
    xrEnumerateSwapchainFormats(session, 0, &n, nullptr);
    std::vector<int64_t> formats(n);
    if (n > 0) {
        xrEnumerateSwapchainFormats(session, n, &n, formats.data());
    }
    for (int64_t f : formats) {
        if (f == (int64_t)MTLPixelFormatBGRA8Unorm_sRGB) return f;
    }
    return (int64_t)MTLPixelFormatBGRA8Unorm;
}


// Create a window-anchored Local2D panel swapchain and fill it once (static
// content: acquire/fill/release once; the layer references the released
// image every frame).
//  variant 0 — crispness panel: opaque fine 8-px checker core with a 24-px
//              half-transparent green border (PREMULTIPLIED bytes), so the
//              border resolves against the desktop where M=0.
//  variant 1 — stacking/alpha panel: UNPREMULTIPLIED orange at a=128 with
//              opaque white diagonal stripes; submitted with
//              XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT (fringing
//              check for the SrcAlpha flatten path).
static bool CreateAndFillL2DPanel(AppXrSession &app, uint32_t w, uint32_t h, int variant, L2DPanel &out)
{
    if (w == 0 || h == 0) {
        return false;
    }

    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sci.format = PickPanelFormat(app.session);
    sci.sampleCount = 1;
    sci.width = w;
    sci.height = h;
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(app.session, &sci, &out.swapchain))) {
        return false;
    }
    out.w = w;
    out.h = h;

    uint32_t n = 0;
    xrEnumerateSwapchainImages(out.swapchain, 0, &n, nullptr);
    std::vector<XrSwapchainImageMetalKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR});
    if (n == 0 || XR_FAILED(xrEnumerateSwapchainImages(out.swapchain, n, &n,
                                                       (XrSwapchainImageBaseHeader *)imgs.data()))) {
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

    size_t stride = (size_t)w * 4;
    uint8_t *buf = (uint8_t *)malloc(stride * h);
    if (buf != NULL) {
        const uint32_t border = 24;
        for (uint32_t y = 0; y < h; y++) {
            uint8_t *row = buf + (size_t)y * stride;
            for (uint32_t x = 0; x < w; x++) {
                uint8_t *px = row + (size_t)x * 4;
                if (variant == 0) {
                    bool inBorder = (x < border || y < border || x >= w - border || y >= h - border);
                    if (inBorder) {
                        // Half-transparent green, PREMULTIPLIED bytes.
                        px[0] = 0;
                        px[1] = 128;
                        px[2] = 0;
                        px[3] = 128;
                    } else {
                        // Opaque fine checker (crispness probe).
                        bool check = (((x / 8) + (y / 8)) & 1) != 0;
                        uint8_t v = check ? 235 : 40;
                        px[0] = v;
                        px[1] = v;
                        px[2] = v;
                        px[3] = 255;
                    }
                } else {
                    bool stripe = (((x + y) / 16) & 1) != 0;
                    if (stripe) {
                        // Opaque white stripes.
                        px[0] = 255;
                        px[1] = 255;
                        px[2] = 255;
                        px[3] = 255;
                    } else {
                        // UNPREMULTIPLIED orange at a=128 — channels carry
                        // the full color; the compositor's SrcAlpha blend
                        // does the multiply.
                        px[0] = 0;
                        px[1] = 165;
                        px[2] = 255;
                        px[3] = 128;
                    }
                }
            }
        }
        id<MTLTexture> tex = (__bridge id<MTLTexture>)imgs[idx].texture;
        [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:buf bytesPerRow:stride];
        free(buf);
    }

    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(out.swapchain, &ri);
    return true;
}

// ============================================================================
// XR_DXR_cursor_depth v5 — a custom cursor sprite for the runtime to draw
// ============================================================================

// DISPLAYXR_CURSOR_DEPTH_SPRITE=custom: a 64x64 cyan ring with a centre dot
// (hotspot = the centre), dark-edged so it reads over the white cube. Filled
// once (acquire / fill / release); the runtime samples the last released
// image every frame, as STRAIGHT alpha.
static bool CreateCursorSprite(AppXrSession &app)
{
    const uint32_t S = 64;
    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sci.format = PickPanelFormat(app.session); // _SRGB when offered: the bytes are display-referred
    sci.sampleCount = 1;
    sci.width = S;
    sci.height = S;
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(app.session, &sci, &app.cursorSpriteSwapchain))) {
        return false;
    }
    uint32_t n = 0;
    xrEnumerateSwapchainImages(app.cursorSpriteSwapchain, 0, &n, nullptr);
    std::vector<XrSwapchainImageMetalKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR});
    if (n == 0 || XR_FAILED(xrEnumerateSwapchainImages(app.cursorSpriteSwapchain, n, &n,
                                                       (XrSwapchainImageBaseHeader *)imgs.data()))) {
        return false;
    }
    XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t idx = 0;
    if (XR_FAILED(xrAcquireSwapchainImage(app.cursorSpriteSwapchain, &ai, &idx))) {
        return false;
    }
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(app.cursorSpriteSwapchain, &wi);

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
            // BGRA, straight alpha: cyan where the ring is, near-black rim.
            px[0] = (uint8_t)(255.0f * ring);
            px[1] = (uint8_t)(220.0f * ring);
            px[2] = 0;
            px[3] = (uint8_t)(255.0f * std::max(ring, edge));
        }
    }
    id<MTLTexture> tex = (__bridge id<MTLTexture>)imgs[idx].texture;
    [tex replaceRegion:MTLRegionMake2D(0, 0, S, S) mipmapLevel:0 withBytes:buf.data() bytesPerRow:(size_t)S * 4];

    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(app.cursorSpriteSwapchain, &ri);
    LOG_INFO("Cursor sprite swapchain created: %ux%u (cyan ring, hotspot = centre)", S, S);
    return true;
}

// ============================================================================
// #1581 — quad-layer probe texture
// ============================================================================

// Fill one static 256x256 BGRA image and hand it to a swapchain (acquire /
// fill / release once; the layers reference the released image every frame).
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
//   - bottom-left quadrant at alpha 128 (STRAIGHT alpha bytes)
//                                  -> the alpha blend. Under quad (A)'s
//                                     STRAIGHT rule the cube must show
//                                     through it; under (C)'s PREMULTIPLIED
//                                     rule the same bytes read brighter; and
//                                     under (B)'s OPAQUE_COVER the quadrant
//                                     is fully opaque. Three quads, three
//                                     outcomes, one texture (#1621).
static bool CreateAndFillQuadTexture(AppXrSession &app, uint32_t size)
{
    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    // ADR-044: display-referred CPU bytes (-replaceRegion: moves them
    // unconverted) belong in an _SRGB swapchain.
    sci.format = PickPanelFormat(app.session);
    sci.sampleCount = 1;
    sci.width = size;
    sci.height = size;
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(app.session, &sci, &g_quadSwapchain))) {
        return false;
    }

    uint32_t n = 0;
    xrEnumerateSwapchainImages(g_quadSwapchain, 0, &n, nullptr);
    std::vector<XrSwapchainImageMetalKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR});
    if (n == 0 || XR_FAILED(xrEnumerateSwapchainImages(g_quadSwapchain, n, &n,
                                                       (XrSwapchainImageBaseHeader *)imgs.data()))) {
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
    uint8_t *buf = (uint8_t *)malloc(stride * size);
    if (buf == nullptr) {
        XrSwapchainImageReleaseInfo rr = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(g_quadSwapchain, &rr);
        return false;
    }

    auto put = [&](uint32_t x, uint32_t y, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
        uint8_t *px = buf + (size_t)y * stride + (size_t)x * 4;
        px[0] = b; px[1] = g; px[2] = r; px[3] = a;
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
            // Coloured checker base.
            bool check = (((x / 24) + (y / 24)) & 1) != 0;
            uint8_t b = check ? 190 : 100;
            uint8_t g = check ? 185 : 75;
            uint8_t r = check ? 120 : 25;

            // Corner blocks, inside the border.
            const bool left = (x >= border && x < border + corner);
            const bool right = (x + border + corner >= size && x + border < size);
            const bool top = (y >= border && y < border + corner);
            const bool bottom = (y + border + corner >= size && y + border < size);
            if (left && top)          { b = 0;   g = 0;   r = 255; }  // TL red
            else if (right && top)    { b = 40;  g = 210; r = 40;  }  // TR green
            else if (left && bottom)  { b = 255; g = 60;  r = 0;   }  // BL blue
            else if (right && bottom) { b = 20;  g = 220; r = 235; }  // BR yellow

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
            if (ink) { b = 15; g = 15; r = 15; }

            // Bottom-left quadrant at half alpha (STRAIGHT alpha bytes).
            uint8_t a = (x < size / 2 && y >= size / 2) ? 128 : 255;

            // Opaque white border last, so it is never punched by the alpha
            // quadrant — it is the measurement fiducial.
            if (x < border || y < border || x + border >= size || y + border >= size) {
                b = g = r = 255;
                a = 255;
            }

            put(x, y, b, g, r, a);
        }
    }

    id<MTLTexture> tex = (__bridge id<MTLTexture>)imgs[idx].texture;
    [tex replaceRegion:MTLRegionMake2D(0, 0, size, size) mipmapLevel:0 withBytes:buf bytesPerRow:stride];
    free(buf);

    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(g_quadSwapchain, &ri);
    g_quadTexSize = size;
    return true;
}

// #1601 — one arraySize=2 swapchain, slice 0 solid blue, slice 1 solid yellow.
// Deliberately solid: the question is "which slice did the compositor sample",
// and any internal structure would only invite reading the answer off the
// wrong feature.
static bool CreateAndFillQuadArrayTexture(AppXrSession &app,
                                          MetalRenderer &renderer) {
  XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
  sci.usageFlags =
      XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
  // ADR-044: the slice colours are display-referred bytes, so the swapchain
  // is _SRGB and the clears below go through a BGRA8Unorm view (a clear value
  // on an _SRGB attachment is LINEAR and would be encoded).
  sci.format = PickPanelFormat(app.session);
  sci.sampleCount = 1;
  sci.width = kQuadArrayTexSize;
  sci.height = kQuadArrayTexSize;
  sci.faceCount = 1;
  sci.arraySize = 2; // the whole point
  sci.mipCount = 1;
  if (XR_FAILED(xrCreateSwapchain(app.session, &sci, &g_quadArraySwapchain))) {
    LOG_INFO("DXR_TEST_QUAD_ARRAY: xrCreateSwapchain(arraySize=2) FAILED");
    return false;
  }

  uint32_t n = 0;
  xrEnumerateSwapchainImages(g_quadArraySwapchain, 0, &n, nullptr);
  std::vector<XrSwapchainImageMetalKHR> imgs(
      n, {XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR});
  if (n == 0 || XR_FAILED(xrEnumerateSwapchainImages(
                    g_quadArraySwapchain, n, &n,
                    (XrSwapchainImageBaseHeader *)imgs.data()))) {
    return false;
  }

  XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  uint32_t idx = 0;
  if (XR_FAILED(xrAcquireSwapchainImage(g_quadArraySwapchain, &ai, &idx))) {
    return false;
  }
  XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = XR_INFINITE_DURATION;
  xrWaitSwapchainImage(g_quadArraySwapchain, &wi);

  id<MTLTexture> tex = (__bridge id<MTLTexture>)imgs[idx].texture;
  bool ok = false;
  if (tex != nil && tex.textureType == MTLTextureType2DArray &&
      tex.arrayLength >= 2) {
    // Fill each slice with a CLEAR RENDER PASS, not -replaceRegion:.
    //
    // This is not a style choice. comp_metal_compositor.m allocates layered
    // swapchain images MTLStorageModePrivate (they have no IOSurface
    // backing and no CPU access path — see the `layered` branch in
    // metal_swapchain_create), so -replaceRegion: on one is invalid and
    // segfaults. A render pass targeting the slice is the supported way to
    // write it, and the descriptor already carries MTLTextureUsageRenderTarget.
    //
    // MTLClearColor components are (r,g,b,a) whatever the pixel format's
    // channel order is, so these are written red-first even though the
    // texture is BGRA8Unorm and the constants above are stored BGRA.
    id<MTLCommandBuffer> cmd = [renderer.commandQueue commandBuffer];
    id<MTLTexture> clearTarget = AppRenderTarget(tex); // raw-byte view of an _SRGB array
    for (uint32_t slice = 0; slice < 2; slice++) {
      const uint8_t *c = (slice == 0) ? kSlice0BGRA : kSlice1BGRA;
      MTLRenderPassDescriptor *rp =
          [MTLRenderPassDescriptor renderPassDescriptor];
      rp.colorAttachments[0].texture = clearTarget;
      rp.colorAttachments[0].slice = slice;
      rp.colorAttachments[0].level = 0;
      rp.colorAttachments[0].loadAction = MTLLoadActionClear;
      rp.colorAttachments[0].storeAction = MTLStoreActionStore;
      rp.colorAttachments[0].clearColor =
          MTLClearColorMake((double)c[2] / 255.0, (double)c[1] / 255.0,
                            (double)c[0] / 255.0, (double)c[3] / 255.0);
      id<MTLRenderCommandEncoder> enc =
          [cmd renderCommandEncoderWithDescriptor:rp];
      [enc endEncoding]; // the clear IS the fill
    }
    [cmd commit];
    // Block: the very next frame submits these quads, and an unfinished
    // clear would show as the wrong colour exactly once -- which would be
    // indistinguishable from the bug under test.
    [cmd waitUntilCompleted];
    ok = true;
  } else {
    // Worth an explicit line: if the runtime handed back a plain 2D
    // texture the probe would silently degrade into "both quads blue",
    // which is indistinguishable from the bug it is meant to detect.
    LOG_INFO("DXR_TEST_QUAD_ARRAY: swapchain image is NOT a 2D array (type=%lu "
             "len=%lu) — probe INVALID",
             (unsigned long)(tex != nil ? tex.textureType : 0),
             (unsigned long)(tex != nil ? tex.arrayLength : 0));
  }

  XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  xrReleaseSwapchainImage(g_quadArraySwapchain, &ri);
  return ok;
}

// ============================================================================
// Event handling
// ============================================================================

static void PollEvents(AppXrSession &app)
{
    XrEventDataBuffer event = {XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(app.instance, &event) == XR_SUCCESS) {
        switch (event.type) {
        case (XrStructureType)XR_TYPE_EVENT_DATA_LOCAL_3D_ZONE_VIEW_SIZE_CHANGED_DXR: {
            // #439 Q4 — for a handle app the view dims are window-derived
            // already, so this should stay silent when the mask activates;
            // it fires on window resize. Log-only: our swapchain is
            // worst-case sized and render dims follow g_windowW/H per frame.
            auto *vsEvent = (XrEventDataLocal3DZoneViewSizeChangedDXR *)&event;
            LOG_INFO("Local-3D-zone view size changed: %ux%u",
                vsEvent->recommendedImageRectWidth, vsEvent->recommendedImageRectHeight);
            break;
        }
        case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
            auto *ssc = (XrEventDataSessionStateChanged *)&event;
            app.sessionState = ssc->state;
            LOG_INFO("Session state changed: %d", ssc->state);

            if (ssc->state == XR_SESSION_STATE_READY) {
                XrSessionBeginInfo beginInfo = {XR_TYPE_SESSION_BEGIN_INFO};
                beginInfo.primaryViewConfigurationType = app.viewConfigType;
                if (XR_SUCCEEDED(xrBeginSession(app.session, &beginInfo))) {
                    app.sessionRunning = true;
                    LOG_INFO("Session started");
                }
            } else if (ssc->state == XR_SESSION_STATE_STOPPING) {
                xrEndSession(app.session);
                app.sessionRunning = false;
                LOG_INFO("Session stopped");
            } else if (ssc->state == XR_SESSION_STATE_EXITING ||
                       ssc->state == XR_SESSION_STATE_LOSS_PENDING) {
                app.exitRequested = true;
            }
            break;
        }
        case (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_CHANGED_DXR: {
            auto* modeEvent = (XrEventDataRenderingModeChangedDXR*)&event;
            // Re-read the table first (it can change with the mode); the
            // event's index stays authoritative.
            EnumerateRenderingModes(app);
            LOG_INFO("Rendering mode changed: %u -> %u",
                modeEvent->previousModeIndex, modeEvent->currentModeIndex);
            app.currentModeIndex = modeEvent->currentModeIndex;
            break;
        }
        case (XrStructureType)XR_TYPE_EVENT_DATA_RENDERING_MODE_TABLE_CHANGED_DXR: {
            // v27: the table changed under an unchanged active index (a live
            // 3D-mode change, ADR-066 C1). Re-read it and retile (#2852).
            auto* tableEvent = (XrEventDataRenderingModeTableChangedDXR*)&event;
            EnumerateRenderingModes(app);
            app.currentModeIndex = tableEvent->activeModeIndex;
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
            app.isEyeTracking = (etEvent->isTracking == XR_TRUE);
            break;
        }
        case (XrStructureType)XR_TYPE_EVENT_DATA_MCP_TOOL_CALL_DXR: {
            // An agent invoked one of our XR_DXR_mcp_tools tools. Fetch the
            // JSON args (two-call idiom; argsSize is the required capacity),
            // act on app state — we're on the main loop, so no locking —
            // and answer. An unanswered call fails to the agent after ~5 s.
            auto *call = (XrEventDataMCPToolCallDXR *)&event;
            char args[512] = {0};
            uint32_t needed = 0;
            if (g_pfnGetMCPToolCallArgs != nullptr) {
                g_pfnGetMCPToolCallArgs(app.session, call->callId, sizeof(args), &needed, args);
            }
            char result[256];
            XrBool32 ok = XR_TRUE;
            if (strcmp(call->toolName, "set_spin") == 0) {
                // Test apps stay dependency-free: hand-scan the one expected
                // numeric key instead of pulling in a JSON parser.
                const char *key = strstr(args, "\"speed_rad_per_sec\"");
                const char *colon = key != nullptr ? strchr(key, ':') : nullptr;
                if (colon != nullptr) {
                    float speed = strtof(colon + 1, nullptr);
                    if (speed < 0.f) speed = 0.f;
                    if (speed > 10.f) speed = 10.f;
                    g_spinSpeed = speed;
                    snprintf(result, sizeof(result), "{\"spin_speed_rad_per_sec\":%.3f}", g_spinSpeed);
                } else {
                    ok = XR_FALSE;
                    snprintf(result, sizeof(result), "{\"error\":\"missing speed_rad_per_sec\"}");
                }
            } else if (strcmp(call->toolName, "get_status") == 0) {
                snprintf(result, sizeof(result),
                         "{\"spin_speed_rad_per_sec\":%.3f,\"session_running\":%s,"
                         "\"rendering_mode_index\":%u}",
                         g_spinSpeed, app.sessionRunning ? "true" : "false", app.currentModeIndex);
            } else {
                ok = XR_FALSE;
                snprintf(result, sizeof(result), "{\"error\":\"unhandled tool\"}");
            }
            if (g_pfnSubmitMCPToolResult != nullptr) {
                g_pfnSubmitMCPToolResult(app.session, call->callId, ok, result);
            }
            break;
        }
        default: break;
        }
        event = {XR_TYPE_EVENT_DATA_BUFFER};
    }
}

// ============================================================================
// Main
// ============================================================================

int main(int argc, char **argv)
{
    signal(SIGINT, SignalHandler);
    signal(SIGTERM, SignalHandler);

    LOG_INFO("=== Metal Cube OpenXR (External Window) ===");

    // #823 actions mode: `--actions` flag or DXR_ACTIONS=1.
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--actions") == 0) {
            g_actionsMode = true;
        }
    }
    {
        const char *e = getenv("DXR_ACTIONS");
        if (e != NULL && e[0] != '\0' && e[0] != '0') {
            g_actionsMode = true;
        }
    }
    if (g_actionsMode) {
        LOG_INFO("Actions mode ENABLED (--actions): khr/simple_controller pose+select+haptic; "
                 "controller markers render as small cubes");
    }

    // #825 hands mode: `--hands` flag or DXR_HANDS=1.
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--hands") == 0) {
            g_handsMode = true;
        }
    }
    {
        const char *e = getenv("DXR_HANDS");
        if (e != NULL && e[0] != '\0' && e[0] != '0') {
            g_handsMode = true;
        }
    }
    if (g_handsMode) {
        LOG_INFO("Hands mode ENABLED (--hands): XR_EXT_hand_tracking joint markers");
    }

    // Stylus mode: `--stylus` flag or DXR_STYLUS=1. The extension is enabled
    // at xrCreateInstance only when asked for.
    g_stylusMode = dxr::StylusRequested(argc, (const char *const *)argv);

    // #439 Phase 3 cases 2/3/4 (see the g_l2dPanel globals block).
    {
        const char *e = getenv("DXR_LOCAL2D_PANEL");
        g_l2dPanel = (e != NULL && e[0] != '\0' && e[0] != '0');
        e = getenv("DXR_LOCAL2D_MASK");
        g_l2dMask = (e != NULL && e[0] != '\0' && e[0] != '0');
        e = getenv("DXR_LOCAL2D_PANEL2");
        g_l2dPanel2 = (e != NULL && e[0] != '\0' && e[0] != '0');
        e = getenv("DXR_HUD");
        if (e != NULL && e[0] == '0') {
            g_input.hudVisible = false;
        }
        if (g_l2dPanel) {
            // Keep the layer list simple while panels are live.
            g_input.hudVisible = false;
            LOG_INFO("DXR_LOCAL2D_PANEL=1 — Local2D panel layer%s%s",
                     g_l2dMask ? " + explicit Tier-2 island mask" : " (implicit mask)",
                     g_l2dPanel2 ? " + second unpremultiplied panel" : "");
        }
    }

    // #1581 quad layers.
    {
        const char *e = getenv("DXR_TEST_QUAD");
        g_quadTest = (e != NULL && e[0] != '\0' && e[0] != '0');
        if (g_quadTest) {
            // The HUD is a window-space layer drawn AFTER the quads; keep it
            // off so the atlas dump is unambiguous.
            g_input.hudVisible = false;
            LOG_INFO("DXR_TEST_QUAD=1 — submitting 3 XrCompositionLayerQuad layers: "
                     "(A) axis-aligned STRAIGHT, (B) yawed OPAQUE_COVER (no blend flags), "
                     "(C) LEFT-eye-only PREMULTIPLIED");
        }
    }

    // #1601 array-slice probe (see the g_quadArrayTest globals block).
    {
      const char *e = getenv("DXR_TEST_QUAD_ARRAY");
      g_quadArrayTest = (e != NULL && e[0] != '\0' && e[0] != '0');
      if (g_quadArrayTest) {
        // Same reason as above: the HUD is a window-space layer drawn
        // after the quads, and it would sit on top of the two rectangles
        // this probe is read from.
        g_input.hudVisible = false;
        LOG_INFO(
            "DXR_TEST_QUAD_ARRAY=1 — one arraySize=2 swapchain, two quads: "
            "LEFT imageArrayIndex=0 (expect BLUE), RIGHT imageArrayIndex=1 "
            "(expect YELLOW). "
            "Right reading BLUE means the slice index was ignored (#1601).");
      }
    }

    // Initialize Metal renderer
    MetalRenderer renderer = {};
    if (!InitRenderer(renderer)) {
        LOG_ERROR("Failed to initialize Metal renderer");
        return 1;
    }

    // Initialize OpenXR FIRST — xrGetSystemProperties needs only instance +
    // system id, and returns the panel desktop position the window below is
    // created at (INV-1.3 ordering: instance → system → properties → window
    // → session).
    AppXrSession app = {};
    if (!InitializeOpenXR(app)) {
        LOG_ERROR("Failed to initialize OpenXR");
        return 1;
    }

    // Create the macOS window (app-owned) on the 3D panel
    if (!CreateMacOSWindow(1512, 823, app.displayScreenLeft, app.displayScreenTop)) {
        LOG_ERROR("Failed to create macOS window");
        return 1;
    }

    if (!GetMetalGraphicsRequirements(app)) {
        LOG_ERROR("Failed to get Metal graphics requirements");
        return 1;
    }

    if (!CreateSession(app, renderer)) {
        LOG_ERROR("Failed to create session");
        return 1;
    }

    if (!CreateSpaces(app)) {
        LOG_ERROR("Failed to create spaces");
        return 1;
    }

    if (!CreateSwapchain(app)) {
        LOG_ERROR("Failed to create swapchain");
        return 1;
    }
    if (app.cursorDepthRuntimeDraw && app.cursorDepthCustomSprite && !CreateCursorSprite(app)) {
        LOG_WARN("Cursor sprite swapchain creation failed - using the runtime's default look");
        app.cursorDepthCustomSprite = false;
    }

    // XR_DXR_cursor_depth (ADR-046): the displayxr-common helper. enable(0)
    // (extension off / opted out) leaves it inert: no structs, no OS cursor.
    dxr::CursorDepth cursor;
    cursor.enable(app.hasCursorDepthExt ? app.cursorDepthSpecVersion : 0);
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
    if (!app.cursorDepthRuntimeDraw) {
        cursor.setDrawMode(dxr::CursorDepth::DrawMode::App);
        cursor.setFootprintBodyOffset(dxr::kCursorCenteredBodyOffset); // our crosshair is centred
    } else if (app.cursorDepthCustomSprite) {
        cursor.setSprite(app.cursorSpriteSwapchain, {0.5f, 0.5f}, 0.01f); // ring: hotspot = centre, 1 cm
    }
    if (app.cursorDepthChainOptions) cursor.setAnchor(app.cursorDepthAnchor);
    cursor.useDepthLayer(app.cursorDepthFromLayer);
    if (!app.cursorDepthMeasured) {
        cursor.setRayCast([&renderer](const dxr::CursorRay &r) -> std::optional<float> {
            float t;
            return RayHitCube(r.origin, r.dir, renderer.cubeRotation, t) ? std::optional<float>(t) : std::nullopt;
        });
    }
    // XR_DXR_cursor_depth v7: the stereo photo (DISPLAYXR_CURSOR_DEPTH_SOURCE=
    // measured, or DISPLAYXR_STEREO_PHOTO=1 alone as a cost baseline).
    {
        const char *sp = getenv("DISPLAYXR_STEREO_PHOTO");
        app.stereoPhoto = app.cursorDepthMeasured || (sp != nullptr && sp[0] == '1');
    }
    const bool stereoPhotoAnimate = []() {
        const char *e = getenv("DISPLAYXR_STEREO_PHOTO_ANIMATE");
        return e != nullptr && e[0] == '1';
    }();
    // The measured-disparity request: dxr::CursorDepth (displayxr-common
    // v2.29.0) predates spec v7, so the source struct is chained here, ahead
    // of the helper: chain() keeps whatever locateInfo.next held as the tail
    // of the hint's chain, which is where the runtime looks for it.
    XrCursorDepthSourceDXR measuredSource = {XR_TYPE_CURSOR_DEPTH_SOURCE_DXR};
    measuredSource.source = XR_CURSOR_DEPTH_SOURCE_MEASURED_DISPARITY_DXR;
    // Spec v9 (ADR-046 Amendment 5): the depth range, chained the same way.
    XrCursorDepthRangeDXR depthRange = {XR_TYPE_CURSOR_DEPTH_RANGE_DXR};
    depthRange.range = XR_CURSOR_DEPTH_RANGE_MODE_BOTH_DXR;
    if (const char *cz = getenv("DISPLAYXR_CUBE_Z")) { // content behind (< 0) or in front of the glass
        float z = 0.0f;
        if (sscanf(cz, "%f", &z) == 1 && std::isfinite(z)) {
            g_cubeZ = z;
            LOG_INFO("DISPLAYXR_CUBE_Z: cube centre at z = %.3f m", g_cubeZ);
        }
    }
    // DISPLAYXR_FRAME_STATS=1: frame interval and xrLocateViews / xrEndFrame
    // CPU time, averaged and logged every 300 frames (the Amendment 3 cost
    // evidence).
    const bool frameStats = []() {
        const char *e = getenv("DISPLAYXR_FRAME_STATS");
        return e != nullptr && e[0] == '1';
    }();
    struct
    {
        uint32_t n = 0;
        double interval_ms = 0, locate_ms = 0, end_ms = 0, end_max_ms = 0;
        double last_frame = 0;
    } fstats;
    if (const char *fx = getenv("DISPLAYXR_CURSOR_DEPTH_UV")) { // scripted cursor for headless verification
        float fu, fv;
        if (sscanf(fx, "%f,%f", &fu, &fv) == 2) cursor.setPointerUV(fu, fv);
    }

    // HUD window-space layer swapchain (XR_EXT_window_space_layer).
    XrHudSwapchain hudSwapchain;
    HudRendererMacOS hudRenderer = {};
    std::vector<id<MTLTexture>> hudSwapchainImages;
    bool hudReady = false;
    if (CreateHudSwapchain(app.session, HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT, hudSwapchain)) {
        std::vector<XrSwapchainImageMetalKHR> hudMetal(hudSwapchain.imageCount,
            {XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR});
        if (XR_SUCCEEDED(xrEnumerateSwapchainImages(hudSwapchain.swapchain,
                hudSwapchain.imageCount, &hudSwapchain.imageCount,
                (XrSwapchainImageBaseHeader*)hudMetal.data()))) {
            hudSwapchainImages.resize(hudSwapchain.imageCount);
            for (uint32_t i = 0; i < hudSwapchain.imageCount; i++) {
                hudSwapchainImages[i] = (__bridge id<MTLTexture>)hudMetal[i].texture;
            }
            if (InitializeHudRenderer(hudRenderer, HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT)) {
                hudReady = true;
                LOG_INFO("HUD window-space layer ready (%ux%u, %u images, format %lld)",
                    HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT, hudSwapchain.imageCount,
                    (long long)hudSwapchain.format);
            } else {
                LOG_WARN("HudRendererMacOS init failed - HUD disabled");
            }
        } else {
            LOG_WARN("Failed to enumerate HUD swapchain images - HUD disabled");
        }
    } else {
        LOG_WARN("Failed to create HUD swapchain - HUD disabled");
    }

    // Initial rendering mode is sourced from the runtime via v13 `isActive`
    // (set during xrEnumerateDisplayRenderingModesDXR above). Fallback is
    // mode 1 (default of app.currentModeIndex). No env-var override here —
    // SIM_DISPLAY_OUTPUT is a runtime-side construct.

    g_input.viewParams.virtualDisplayHeight = 0.24f;
    g_input.initialVirtualDisplayHeight = g_input.viewParams.virtualDisplayHeight;
    g_input.nominalViewerZ = app.nominalViewerZ;

    LOG_INFO("Entering main loop... (ESC to quit, drag to rotate, WASD to move, Space to reset)");
    LOG_INFO("Controls: WASD/QE=Move, Drag=Look, Scroll=Scale, Space=Reset, V=Mode, Shift+Tab=HUD, ESC=Quit");

    auto lastTime = std::chrono::high_resolution_clock::now();

    while (g_running && !app.exitRequested) {
        auto now = std::chrono::high_resolution_clock::now();
        float dt = std::chrono::duration<float>(now - lastTime).count();
        lastTime = now;

        PumpMacOSEvents();
        PollEvents(app);

        // T: flip the session's eye-tracking preference MANAGED <-> MANUAL.
        if (g_input.eyeTrackingModeToggleRequested) {
            g_input.eyeTrackingModeToggleRequested = false;
            if (app.pfnRequestEyeTrackingModeEXT != nullptr && app.session != XR_NULL_HANDLE) {
                const XrEyeTrackingModeDXR newMode = app.activeEyeTrackingMode == XR_EYE_TRACKING_MODE_MANAGED_DXR
                    ? XR_EYE_TRACKING_MODE_MANUAL_DXR : XR_EYE_TRACKING_MODE_MANAGED_DXR;
                const XrResult etResult = app.pfnRequestEyeTrackingModeEXT(app.session, newMode);
                LOG_INFO("Eye tracking mode -> %s (%s)",
                    newMode == XR_EYE_TRACKING_MODE_MANUAL_DXR ? "MANUAL" : "MANAGED",
                    XR_SUCCEEDED(etResult) ? "OK" : "unsupported");
            } else {
                LOG_INFO("Eye tracking mode key ignored: xrRequestEyeTrackingModeDXR unavailable");
            }
        }

        // MANUAL eye-tracking demo: the app's own tracker-loss transition (the
        // display does nothing in MANUAL). Its depth factor multiplies the
        // rig's ipdFactor below; LENS_2D also asks for the lens. Fed last
        // frame's per-frame tracking state.
        {
            const bool manualEt = app.activeEyeTrackingMode == XR_EYE_TRACKING_MODE_MANUAL_DXR;
            // A mode that advertises no viewer tracking has no face to lose:
            // the bar says "No tracking" (the runtime's per-mode hasTracking).
            g_lossDirector.SetModeTracking(g_modeTracking.Update(app.pfnEnumerateDisplayRenderingModesEXT,
                                                                 app.session, app.currentModeIndex, dt));
            dxr_demo::TrackingLossStep(
                g_lossDirector, dt, manualEt, app.isEyeTracking, &g_lossPresetCycleRequested,
                [](const char *line) { LOG_INFO("%s", line); },
                [&app](int lens) {
                    return app.pfnRequestDisplayModeEXT != nullptr && app.session != XR_NULL_HANDLE &&
                           XR_SUCCEEDED(app.pfnRequestDisplayModeEXT(
                               app.session, lens ? XR_DISPLAY_MODE_3D_DXR : XR_DISPLAY_MODE_2D_DXR));
                });
            g_statusBar.enabled = app.pfnRequestEyeTrackingModeEXT != nullptr;
            g_statusBar.fraction = manualEt ? g_lossDirector.Ipd() : 1.0f;
            g_lossDirector.BarColor(manualEt, g_statusBar.rgb);
            g_lossDirector.BarLabel(manualEt, g_statusBar.label, sizeof(g_statusBar.label));
        }

        // Rendering mode requests (V=cycle next, 0-8=jump absolute) go through
        // displayxr-common's dxr::ModeSwitch::step() — the same sequencer the
        // Windows apps drive via XrSessionUpdateModeSwitch: it eases
        // g_input.viewParams.ipdFactor around the switch and says on which frame
        // to call xrRequestDisplayRenderingModeDXR (README "Smooth 2D<->3D
        // transitions"). The runtime owns the current mode; the
        // XrEventDataRenderingModeChangedDXR event updates app.currentModeIndex.
        {
            int32_t want = -1;
            if (g_input.cycleRenderingModeRequested) {
                g_input.cycleRenderingModeRequested = false;
                want = dxr::ModeSwitch::cycleTarget(app.currentModeIndex, app.renderingModeCount);
            }
            if (g_input.absoluteRenderingModeRequested >= 0) {
                want = g_input.absoluteRenderingModeRequested;
                g_input.absoluteRenderingModeRequested = -1;
            }
            if (app.sessionRunning) {
                const int32_t knob = g_modeSwitchKnob.poll(dt, app.currentModeIndex, app.renderingModeCount,
                                                           app.renderingModeViewCounts);
                if (knob >= 0) want = knob;
            }
            const bool canRequest = app.session != XR_NULL_HANDLE && app.pfnRequestDisplayRenderingModeEXT;
            const bool wasActive = g_modeSwitch.active();
            const dxr::ModeSwitchFrame f = g_modeSwitch.step(
                dt, canRequest ? want : -1, app.renderingModeCount, app.renderingModeViewCounts,
                app.currentModeIndex, g_input.viewParams.steadyIpdFactor);
            g_input.viewParams.ipdFactor = f.ipd;
            if (f.fire && canRequest)
                app.pfnRequestDisplayRenderingModeEXT(app.session, f.mode);
            if (g_modeSwitchKnob.tracing() && (wasActive || g_modeSwitch.active()))
                LOG_INFO("ModeSwitch trace: dt=%.4f ipd=%.4f fire=%d mode=%u current=%u", dt, f.ipd,
                         (int)f.fire, f.mode, app.currentModeIndex);
        }

        UpdateCameraMovement(g_input, dt, app.displayHeightM);

        if (!app.sessionRunning) {
            usleep(10000);
            continue;
        }

        // Update animation
        renderer.cubeRotation += dt * g_spinSpeed; // agent-settable via cube-metal__set_spin

        // #1581: create + fill the quad probe texture once the session runs.
        if (g_quadTest && !g_quadActive && g_frameCounter >= g_l2dActivationFrame) {
            static bool quadAttempted = false;
            if (!quadAttempted) {
                quadAttempted = true;
                g_quadActive = CreateAndFillQuadTexture(app, 256);
                LOG_INFO("Quad probe texture %s (256x256)", g_quadActive ? "ready" : "FAILED");
            }
        }

        // #1601: same lifecycle, separate swapchain.
        if (g_quadArrayTest && !g_quadArrayActive &&
            g_frameCounter >= g_l2dActivationFrame) {
          static bool quadArrayAttempted = false;
          if (!quadArrayAttempted) {
            quadArrayAttempted = true;
            g_quadArrayActive = CreateAndFillQuadArrayTexture(app, renderer);
            LOG_INFO("Quad array probe %s (128x128 x2 slices)",
                     g_quadArrayActive ? "ready" : "FAILED");
          }
        }

        // #439 cases 2/3/4 activation: create + fill the panel swapchain(s)
        // (+ the explicit Tier-2 island mask for case 2) a few frames in,
        // once the session is running and window dims are settled.
        if (g_l2dPanel && !g_l2dActive && g_frameCounter >= g_l2dActivationFrame) {
            static bool attempted = false;
            if (!attempted) {
                attempted = true;
                uint32_t winW = g_windowW;
                uint32_t winH = g_windowH;
                uint32_t pw = winW * 3 / 8;
                uint32_t ph = winH * 5 / 16;
                // #491 validation aid: DXR_LOCAL2D_OVERCUBE centers the panel
                // over the cube + uses the diagonal-stripes variant (clearest
                // read of translucent-2D-over-3D glass).
                const char *oc = getenv("DXR_LOCAL2D_OVERCUBE");
                bool overCube = (oc && *oc == '1');
                int p1variant = overCube ? 1 : 0;
                if (overCube) {
                    g_panel1Rect.offset = {(int32_t)(winW / 2 - pw / 2), (int32_t)(winH / 2 - ph / 2)};
                } else {
                    g_panel1Rect.offset = {(int32_t)(winW / 16), (int32_t)(winH * 9 / 16)};
                }
                g_panel1Rect.extent = {(int32_t)pw, (int32_t)ph};
                bool ok = CreateAndFillL2DPanel(app, pw, ph, p1variant, g_panel1);

                if (ok && g_l2dPanel2) {
                    // Overlaps panel 1's top-right quadrant — list-order
                    // stacking check (panel 2 is later in the list = on top).
                    g_panel2Rect.offset = {g_panel1Rect.offset.x + (int32_t)(pw / 2),
                                           g_panel1Rect.offset.y - (int32_t)(ph / 4)};
                    g_panel2Rect.extent = {(int32_t)pw, (int32_t)ph};
                    ok = CreateAndFillL2DPanel(app, pw, ph, 1, g_panel2);
                }

                if (ok && g_l2dMask && app.hasLocal3DZoneExt &&
                    app.pfnCreateLocal3DZoneMaskEXT != nullptr &&
                    app.pfnSetLocal3DZoneFromRectsEXT != nullptr &&
                    app.pfnSubmitLocal3DZoneEXT != nullptr) {
                    XrLocal3DZoneMaskCreateInfoDXR mci = {
                        (XrStructureType)XR_TYPE_LOCAL_3D_ZONE_MASK_CREATE_INFO_DXR};
                    mci.maskWidth = 0; // runtime picks the window backing size
                    mci.maskHeight = 0;
                    ok = XR_SUCCEEDED(app.pfnCreateLocal3DZoneMaskEXT(app.session, &mci,
                                                                      &app.local3DZoneMask));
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
                        ok = XR_SUCCEEDED(app.pfnSetLocal3DZoneFromRectsEXT(app.local3DZoneMask, 2,
                                                                            islands)) &&
                             XR_SUCCEEDED(app.pfnSubmitLocal3DZoneEXT(app.local3DZoneMask));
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

        // Wait frame
        XrFrameWaitInfo waitInfo = {XR_TYPE_FRAME_WAIT_INFO};
        XrFrameState frameState = {XR_TYPE_FRAME_STATE};
        if (XR_FAILED(xrWaitFrame(app.session, &waitInfo, &frameState))) {
            continue;
        }

        XrFrameBeginInfo beginInfo = {XR_TYPE_FRAME_BEGIN_INFO};
        if (XR_FAILED(xrBeginFrame(app.session, &beginInfo))) {
            continue;
        }

        // #823 actions mode: sync + locate the controllers for this frame's
        // display time; the renderer picks the results up from g_actions.
        if (g_actionsMode) {
            UpdateActions(app.session, app.localSpace, frameState.predictedDisplayTime);
        }
        if (g_handsMode) {
            UpdateHands(app.localSpace, frameState.predictedDisplayTime);
        }
        // Stylus mode: after --actions (it re-syncs both sets together).
        if (g_stylusMode) {
            dxr::StylusUpdate(g_stylus, app.session, app.localSpace, frameState.predictedDisplayTime,
                              g_actionsMode ? g_actions.actionSet : XR_NULL_HANDLE);
            dxr::StylusBuildDraws(g_stylus, 1.0f, g_stylusDraws);
        }

        std::vector<XrView> views(app.configViews.size(), {XR_TYPE_VIEW});
        XrViewState viewState = {XR_TYPE_VIEW_STATE};
        XrViewLocateInfo locateInfo = {XR_TYPE_VIEW_LOCATE_INFO};
        locateInfo.viewConfigurationType = app.viewConfigType;
        locateInfo.displayTime = frameState.predictedDisplayTime;
        locateInfo.space = app.localSpace;

        // XR_DXR_view_rig (#396 W7): drive the runtime rig matching the app's
        // current mode (C selects the rig) with the app's tunables — the
        // runtime owns the window resolve and the Kooima math, and returns
        // render-ready XrView{pose, fov}. Per-locate semantics: chain the rig
        // on every consume locate. The raw result struct feeds the HUD's
        // display-space eye readout (under the rig, views[] carries world
        // eyes, not raw display eyes).
        const bool useRig =
            app.hasViewRigExt && app.displayWidthM > 0 && app.displayHeightM > 0;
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
                cameraRig.ipdFactor = g_input.viewParams.ipdFactor * g_lossDirector.Ipd();
                cameraRig.parallaxFactor = g_input.viewParams.parallaxFactor;
                cameraRig.convergenceDiopters = g_input.viewParams.invConvergenceDistance;
                cameraRig.verticalFov =
                    2.0f * atanf(CAMERA_HALF_TAN_VFOV / g_input.viewParams.zoomFactor);
                // metersToVirtual carries the eye scale the C-toggle converter
                // derived from the display rig, so the camera rig reproduces the
                // display rig exactly.
                cameraRig.metersToVirtual = g_input.viewParams.cameraM2v;
                locateInfo.next = &cameraRig;
            } else {
                displayRig.pose = rigPose;
                displayRig.virtualDisplayHeight =
                    g_input.viewParams.virtualDisplayHeight / g_input.viewParams.scaleFactor;
                displayRig.ipdFactor = g_input.viewParams.ipdFactor * g_lossDirector.Ipd();
                displayRig.parallaxFactor = g_input.viewParams.parallaxFactor;
                displayRig.perspectiveFactor = g_input.viewParams.perspectiveFactor;
                locateInfo.next = &displayRig;
            }
            viewState.next = &viewRigRaw;
        }

        // XR_DXR_view_rig spec 6 (ADR-034 Amendment 9) dev switch:
        // DXR_VIEW_RIG_FOLLOW=1 asks the runtime to move this rig with its
        // navigation (fly camera / a navigating input provider, e.g. net_input
        // NAVIGATION=1 + scripts/net_input_feeder.py --nav). Off by default.
        // =0 sets no bit but logs the same view-pose line, as the control.
        static const char *followEnv = getenv("DXR_VIEW_RIG_FOLLOW");
        static const bool followNav = followEnv != nullptr && followEnv[0] == '1';
        XrViewRigFollowDXR rigFollow = {XR_TYPE_VIEW_RIG_FOLLOW_DXR};
        if (useRig && followNav && app.viewRigSpecVersion >= 6) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                LOG_INFO("DXR_VIEW_RIG_FOLLOW=1: the view rig follows navigation (XR_DXR_view_rig v%u)",
                         app.viewRigSpecVersion);
            }
            rigFollow.flags = XR_VIEW_RIG_FOLLOW_NAVIGATION_BIT_DXR;
            rigFollow.next = locateInfo.next;
            locateInfo.next = &rigFollow;
        }

        // XR_DXR_cursor_depth (ADR-046): pointer UV, the footprint hit test
        // against the previous locate's views (a frame late, which the
        // runtime's filter absorbs), and the hint / draw-request / state
        // structs on both chains. Inert when the extension is off.
        if (app.cursorDepthMeasured && cursor.enabled()) {
            measuredSource.next = locateInfo.next;
            locateInfo.next = &measuredSource;
        }
        if (app.cursorDepthRangeBoth && cursor.enabled()) {
            depthRange.next = locateInfo.next;
            locateInfo.next = &depthRange;
        }
        cursor.chain(locateInfo, viewState);

        // Multi-screen M3 (XR_DXR_display_info v22): when the window spans
        // displays the runtime hands out one view set per display; which views
        // belong to which display (and its segment rect) comes back here.
        XrViewActivityStateDXR viewActivity = {XR_TYPE_VIEW_ACTIVITY_STATE_DXR};
        XrViewDisplayBindingDXR viewBindingStorage[4] = {};
        XrViewDisplayBindingsDXR viewBindings = {XR_TYPE_VIEW_DISPLAY_BINDINGS_DXR};
        viewBindings.bindingCapacityInput = 4;
        viewBindings.bindings = viewBindingStorage;
        viewBindings.next = viewState.next;
        viewActivity.next = &viewBindings;
        viewState.next = &viewActivity;

        // Per-frame eye-tracking state (#441): isTracking + the ACTIVE mode,
        // which the T toggle and the tracking-loss director read.
        XrViewEyeTrackingStateDXR eyeTrackingState = {};
        eyeTrackingState.type = (XrStructureType)XR_TYPE_VIEW_EYE_TRACKING_STATE_DXR;
        if (app.hasDisplayInfoExt) {
            eyeTrackingState.next = viewState.next;
            viewState.next = &eyeTrackingState;
        }

        uint32_t viewCount = 0;
        const double tLocate0 = frameStats ? CFAbsoluteTimeGetCurrent() : 0.0;
        const XrResult locateResult =
            xrLocateViews(app.session, &locateInfo, &viewState, (uint32_t)views.size(), &viewCount, views.data());
        if (XR_SUCCEEDED(locateResult) && app.hasDisplayInfoExt) {
            app.isEyeTracking = eyeTrackingState.isTracking == XR_TRUE;
            app.activeEyeTrackingMode = (uint32_t)eyeTrackingState.activeMode;
        }
        if (frameStats) {
            fstats.locate_ms += (CFAbsoluteTimeGetCurrent() - tLocate0) * 1e3;
        }

        if (cursor.enabled()) {
            const bool d3 = (app.currentModeIndex < app.renderingModeCount)
                ? app.renderingModeDisplay3D[app.currentModeIndex] : true;
            const uint32_t mvc = (app.currentModeIndex < app.renderingModeCount)
                ? app.renderingModeViewCounts[app.currentModeIndex] : 2;
            // Hides / shows the OS cursor; remembers the views for next frame.
            cursor.afterLocate(views.data(), d3 ? (mvc < viewCount ? mvc : viewCount) : 1);

            // App mode: we draw the crosshair from the placement.
            const XrCursorDepthPlacementDXR &placement = cursor.placement();
            g_cursorDraw.active = cursor.appShouldDraw();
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
            const bool cursorHasContent = (app.cursorDepthFromLayer || app.cursorDepthMeasured)
                                              ? placement.targetDisparity != 0.0f
                                              : cursor.hint().hasContent == XR_TRUE;
            // Measured source: the answer evolves as readbacks land, so log it
            // once a second rather than only the first few placements.
            if (app.cursorDepthMeasured && cursor.pointerInCanvas() && g_frameCounter % 60 == 30) {
                LOG_INFO("cursor_depth measured: uv=(%.3f,%.3f) target=%.4f disparity=%.4f active=%d willDraw=%d",
                         cursor.hint().cursorUV.x, cursor.hint().cursorUV.y, placement.targetDisparity,
                         placement.disparity, (int)placement.isActive, (int)cursor.drawState().willDraw);
            }
            if (placement.isActive && cursorHasContent && cursorLogged < 3) {
                cursorLogged++;
                LOG_INFO("cursor_depth: uv=(%.3f,%.3f) target=%.3f disparity=%.3f h=%.4f pos=(%.3f,%.3f,%.3f)",
                         cursor.hint().cursorUV.x, cursor.hint().cursorUV.y, placement.targetDisparity,
                         placement.disparity, placement.height, placement.pose.position.x,
                         placement.pose.position.y, placement.pose.position.z);
            }
        }

        // Capture the runtime's resolved CANVAS size (the window client area in
        // meters) — the physical_height_m the Kooima/rig math runs on, which the
        // C-toggle converter must match (windowed → smaller than the display).
        if (useRig && viewRigRaw.canvasSizeMeters.height > 0.0f) {
            g_input.canvasWidthM = viewRigRaw.canvasSizeMeters.width;
            g_input.canvasHeightM = viewRigRaw.canvasSizeMeters.height;
        }

        // Spec 6 dev switch: show the follow in the log - the view pose the
        // runtime returned against the pose this app declared (~1 Hz).
        if (useRig && followEnv != nullptr && viewCount > 0) {
            static int followLogCounter = 0;
            if (followLogCounter++ % 60 == 0) {
                const XrPosef &v = views[0].pose;
                LOG_INFO("view-rig FOLLOW=%d: declared pos=(%.3f,%.3f,%.3f) -> view[0] pos=(%.3f,%.3f,%.3f) "
                         "ori=(%.3f,%.3f,%.3f,%.3f)",
                         rigFollow.flags != 0 ? 1 : 0, rigPose.position.x, rigPose.position.y, rigPose.position.z, v.position.x,
                         v.position.y, v.position.z, v.orientation.x, v.orientation.y, v.orientation.z,
                         v.orientation.w);
            }
        }

        // XR_DXR_view_rig raw-channel verification (#396 W7): one-shot proof
        // the raw channel reports the DP's full per-view set.
        if (useRig) {
            static int rawLogged = 0;
            if (rawLogged < 3) {
                rawLogged++;
                LOG_INFO("view-rig RAW: eyeCountOutput=%u viewCount=%u isTracking=%d",
                         viewRigRaw.eyeCountOutput, viewCount, (int)viewRigRaw.isTracking);
                for (uint32_t i = 0; i < viewRigRaw.eyeCountOutput && i < 8; i++) {
                    LOG_INFO("  rawEyes[%u]=(%.4f,%.4f,%.4f)", i, viewRigRaw.rawEyes[i].x,
                             viewRigRaw.rawEyes[i].y, viewRigRaw.rawEyes[i].z);
                }
            }
        }

        // Acquire swapchain image
        XrSwapchainImageAcquireInfo acqInfo = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        uint32_t imageIndex = 0;
        if (XR_FAILED(xrAcquireSwapchainImage(app.swapchain.swapchain, &acqInfo, &imageIndex))) {
            LOG_WARN("xrAcquireSwapchainImage failed");
            XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
            endInfo.displayTime = frameState.predictedDisplayTime;
            endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            xrEndFrame(app.session, &endInfo);
            continue;
        }

        XrSwapchainImageWaitInfo waitImgInfo = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        waitImgInfo.timeout = XR_INFINITE_DURATION;
        xrWaitSwapchainImage(app.swapchain.swapchain, &waitImgInfo);

        // XR_DXR_cursor_depth 3a: the depth image submitted with the layer.
        id<MTLTexture> depthTarget = nil;
        if (app.cursorDepthFromLayer) {
            uint32_t depthIndex = 0;
            if (XR_SUCCEEDED(xrAcquireSwapchainImage(app.depthSwapchain.swapchain, &acqInfo, &depthIndex))) {
                xrWaitSwapchainImage(app.depthSwapchain.swapchain, &waitImgInfo);
                depthTarget = app.depthSwapchain.images[depthIndex];
            }
        }

        bool rendered = false;
        bool display3D = (app.currentModeIndex < app.renderingModeCount)
            ? app.renderingModeDisplay3D[app.currentModeIndex] : true;

        // Get N-view mode info from enumerated rendering modes
        uint32_t modeViewCount = (app.currentModeIndex < app.renderingModeCount)
            ? app.renderingModeViewCounts[app.currentModeIndex] : 2;
        uint32_t tileColumns = (app.currentModeIndex < app.renderingModeCount)
            ? app.renderingModeTileColumns[app.currentModeIndex] : 2;
        uint32_t tileRows = (app.currentModeIndex < app.renderingModeCount)
            ? app.renderingModeTileRows[app.currentModeIndex] : 1;
        int eyeCount = display3D ? (int)modeViewCount : 1;

        // ADR-041: the projection layer must carry EVERY view xrLocateViews
        // returned, not just the ones the active mode renders. Render eyeCount
        // tiles, submit locatedCount views, alias the inactive tail below.
        uint32_t locatedCount = (viewCount > 0) ? viewCount : (uint32_t)eyeCount;
        if (eyeCount > (int)locatedCount) eyeCount = (int)locatedCount;

        // Multi-screen M3: render EVERY view set (the sum is activeViewCount),
        // each set's local view j into tile j at that display's segment rect
        // (placed below once the tile size is known). Same recipe as
        // cube_handle_d3d11_win / cube_handle_vk_linux.
        const bool routedViews = display3D &&
                                 app.viewConfigType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_MULTIVIEW_DXR &&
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
        {
            static std::string lastBindings;
            std::string now = routedViews ? "routed" : "single";
            for (uint32_t b = 0; routedViews && b < viewBindings.bindingCountOutput; b++) {
                const XrViewDisplayBindingDXR &vb = viewBindingStorage[b];
                char buf[160];
                snprintf(buf, sizeof(buf), " [display 0x%llx views %u..%u at %d,%d %dx%d]",
                         (unsigned long long)vb.displayId, vb.firstView, vb.firstView + vb.viewCount - 1,
                         vb.segmentRect.offset.x, vb.segmentRect.offset.y, vb.segmentRect.extent.width,
                         vb.segmentRect.extent.height);
                now += buf;
            }
            if (now != lastBindings) {
                LOG_INFO("view sets: %s (activeViewCount=%u, rendering %d)", now.c_str(),
                         viewActivity.activeViewCount, eyeCount);
                lastBindings = now;
            }
        }

        // Dynamic arrays for N-view rendering
        std::vector<XrCompositionLayerProjectionView> projViews(locatedCount, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
        std::vector<XrCompositionLayerDepthInfoKHR> depthInfos(locatedCount, {XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR});

        // Render
        if (frameState.shouldRender && viewCount >= 1) {
            // Save display-space eye positions for the HUD. Under the rig,
            // views[] carries render-ready world eyes — the raw channel
            // (XrViewDisplayRawDXR) keeps the HUD readout in display space.
            app.eyeCount = modeViewCount;
            if (useRig && viewRigRaw.eyeCountOutput > 0) {
                for (uint32_t v = 0; v < viewRigRaw.eyeCountOutput && v < 8; v++) {
                    app.eyePositions[v][0] = viewRigRaw.rawEyes[v].x;
                    app.eyePositions[v][1] = viewRigRaw.rawEyes[v].y;
                    app.eyePositions[v][2] = viewRigRaw.rawEyes[v].z;
                }
            } else {
                for (uint32_t v = 0; v < viewCount && v < 8; v++) {
                    app.eyePositions[v][0] = views[v].pose.position.x;
                    app.eyePositions[v][1] = views[v].pose.position.y;
                    app.eyePositions[v][2] = views[v].pose.position.z;
                }
            }

            // Compute render dims from enumerated mode info
            float scaleX = (app.currentModeIndex < app.renderingModeCount)
                ? app.renderingModeScaleX[app.currentModeIndex] : 0.5f;
            float scaleY = (app.currentModeIndex < app.renderingModeCount)
                ? app.renderingModeScaleY[app.currentModeIndex] : 0.5f;
            app.recommendedViewScaleX = scaleX;
            app.recommendedViewScaleY = scaleY;
            uint32_t maxTileW = tileColumns > 0 ? app.swapchain.width / tileColumns : app.swapchain.width;
            uint32_t maxTileH = tileRows > 0 ? app.swapchain.height / tileRows : app.swapchain.height;
            uint32_t renderW, renderH;
            if (!display3D) {
                // 2D: the single view fills the full content region — window ×
                // the active mode's view scale (#575; same window×scale recipe
                // the 3D branch uses). Dropping the scale left the view
                // under-filling the 2D tile → content shifted left + right eye
                // black on DPs whose 2D scale != 1.0. (No-op on sim_display's
                // 1.0×1.0 2D, but keeps the recipe identical to d3d11/vk/gl/d3d12.)
                renderW = (uint32_t)(g_windowW * scaleX);
                renderH = (uint32_t)(g_windowH * scaleY);
                if (renderW > app.swapchain.width) renderW = app.swapchain.width;
                if (renderH > app.swapchain.height) renderH = app.swapchain.height;
            } else {
                renderW = (uint32_t)(g_windowW * scaleX);
                renderH = (uint32_t)(g_windowH * scaleY);
                if (renderW > maxTileW) renderW = maxTileW;
                if (renderH > maxTileH) renderH = maxTileH;
            }
            // XR_DXR_cursor_depth v7 cost runs: DISPLAYXR_STEREO_PHOTO_VIEW=WxH
            // submits each view at that size (960x1080 = 1080p SBS, 1920x2160 =
            // 4K SBS), capped by the swapchain's tile. Same canvas, more pixels.
            if (app.stereoPhoto && display3D) {
                static uint32_t forceW = 0, forceH = 0;
                static bool parsed = false;
                if (!parsed) {
                    parsed = true;
                    const char *e = getenv("DISPLAYXR_STEREO_PHOTO_VIEW");
                    if (e != nullptr && sscanf(e, "%ux%u", &forceW, &forceH) == 2) {
                        LOG_INFO("stereo photo: forcing %ux%u per view (tile max %ux%u)", forceW, forceH, maxTileW,
                                 maxTileH);
                    }
                }
                if (forceW > 0 && forceH > 0) {
                    renderW = forceW < maxTileW ? forceW : maxTileW;
                    renderH = forceH < maxTileH ? forceH : maxTileH;
                }
            }
            g_renderW = renderW;
            g_renderH = renderH;

            // --- Consume the runtime's render-ready XrView{pose, fov} ---
            // (#396 W7) Only clip policy stays app-side, by design (fov is
            // clip-independent). Camera rig: same absolute clip as the old
            // app-side camera path. Display rig: ZDP-anchored clip (near =
            // ez - vH, far = ez + 1000·vH; ez = rig-local z of the view
            // pose). mat4_from_xr_fov is Metal [0,1]-native — no remap.
            const float rigVH =
                g_input.viewParams.virtualDisplayHeight / g_input.viewParams.scaleFactor;

            // Multi-screen M3: per-view placement under routing — the display's
            // segment rect (window px) scaled into the tile, edges rounded
            // independently so two segments sharing a seam share the column.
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
                    const int32_t x1 =
                        (int32_t)lroundf((float)(vb.segmentRect.offset.x + vb.segmentRect.extent.width) * fx);
                    const int32_t y1 =
                        (int32_t)lroundf((float)(vb.segmentRect.offset.y + vb.segmentRect.extent.height) * fy);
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
            std::vector<EyeRenderParams> eyeParams(eyeCount);
            for (int eye = 0; eye < eyeCount; eye++) {
                const bool placed = routedViews && eye < 8 && viewPlace[eye].set;
                int vi = eye < (int)viewCount ? eye : 0;
                XrFovf submitFov = views[vi].fov;
                float nearZ = 0.01f, farZ = 100.0f;
                if (useRig && !rigCamera) {
                    float ez = RigLocalEyeZ(rigPose, views[vi].pose.position);
                    nearZ = (ez - rigVH > 0.001f) ? (ez - rigVH) : 0.001f;
                    farZ = ez + 1000.0f * rigVH;
                }
                mat4_view_from_xr_pose(eyeParams[eye].viewMat, views[vi].pose);
                mat4_from_xr_fov(eyeParams[eye].projMat, views[vi].fov, nearZ, farZ);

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

                projViews[eye].subImage.swapchain = app.swapchain.swapchain;
                projViews[eye].subImage.imageRect.offset = {(int32_t)vpX, (int32_t)vpY};
                projViews[eye].subImage.imageRect.extent = {(int32_t)vpW, (int32_t)vpH};
                projViews[eye].subImage.imageArrayIndex = 0;
                projViews[eye].pose = views[eye < (int)viewCount ? eye : 0].pose;
                projViews[eye].fov = submitFov;

                // Same rect in the depth swapchain, and the clip planes this
                // eye's projection used (mat4_from_xr_fov: [0,1], near -> 0).
                depthInfos[eye].subImage = projViews[eye].subImage;
                depthInfos[eye].subImage.swapchain = app.depthSwapchain.swapchain;
                depthInfos[eye].minDepth = 0.0f;
                depthInfos[eye].maxDepth = 1.0f;
                depthInfos[eye].nearZ = nearZ;
                depthInfos[eye].farZ = farZ;
            }

            // ADR-041: fill the inactive tail [eyeCount, locatedCount). Each
            // keeps its OWN located pose/fov; only the subimage is aliased onto
            // view 0's, and the runtime discards those pixels.
            DxrAliasInactiveViews(projViews.data(), views.data(), locatedCount, (uint32_t)eyeCount);

            // XR_KHR_composition_layer_depth is all-or-nothing per layer: the
            // aliased inactive tail carries view 0's depth like its colour.
            if (depthTarget != nil) {
                for (uint32_t i = 0; i < locatedCount; i++) {
                    if (i >= (uint32_t)eyeCount) depthInfos[i] = depthInfos[0];
                    depthInfos[i].next = nullptr;
                    projViews[i].next = &depthInfos[i];
                }
            }

            if (app.stereoPhoto) {
                BlitStereoPhoto(renderer, app.swapchain.images[imageIndex], eyeParams.data(), eyeCount,
                                stereoPhotoAnimate ? (uint32_t)g_frameCounter : 0u);
            } else {
                RenderScene(renderer, app.swapchain.images[imageIndex], eyeParams.data(), eyeCount, depthTarget);
            }

            // 'I' key: snapshot the multi-view atlas via the runtime-owned
            // XR_DXR_atlas_capture (W6 of #396) — the runtime does the readback
            // from its own atlas image, so the app keeps no staging texture.
            // PROJECTION_ONLY = the app's own projection atlas, pre-compose.
            // Skipped for mono (1×1) layouts; the runtime appends
            // "_atlas_<viewCount>_<cols>x<rows>.png".
            if (g_input.captureAtlasRequested) {
                g_input.captureAtlasRequested = false;
                if (app.pfnCaptureAtlasEXT && app.session != XR_NULL_HANDLE) {
                    if (display3D && (tileColumns > 1 || tileRows > 1)) {
                        std::string prefix = dxr_capture::MakeCaptureAtlasPrefix(
                            "cube_handle_metal_macos", tileColumns, tileRows);
                        XrAtlasCaptureInfoDXR info = {XR_TYPE_ATLAS_CAPTURE_INFO_DXR};
                        info.next = nullptr;
                        info.stage = XR_ATLAS_CAPTURE_STAGE_PROJECTION_ONLY_DXR;
                        strncpy(info.pathPrefix, prefix.c_str(),
                                XR_ATLAS_CAPTURE_PATH_MAX_DXR - 1);
                        info.pathPrefix[XR_ATLAS_CAPTURE_PATH_MAX_DXR - 1] = '\0';
                        XrResult cr = app.pfnCaptureAtlasEXT(app.session, &info, nullptr);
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
        }

        // Release swapchain image
        XrSwapchainImageReleaseInfo relInfo = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(app.swapchain.swapchain, &relInfo);
        if (depthTarget != nil) {
            xrReleaseSwapchainImage(app.depthSwapchain.swapchain, &relInfo);
        }

        // Render the HUD into the window-space layer swapchain (when visible).
        bool hudSubmitted = false;
        if (hudReady && g_input.hudVisible && rendered && frameState.shouldRender) {
            uint32_t hudIndex = 0;
            if (AcquireHudSwapchainImage(hudSwapchain, hudIndex)) {
                uint32_t rowPitch = 0;
                const void* pixels = RenderHudAndMap(hudRenderer, &rowPitch,
                    g_hudSessionText, g_hudModeText, g_hudPerfText, g_hudDisplayText,
                    g_hudEyeText, g_hudCameraText, g_hudStereoText, g_hudHelpText);
                if (pixels) {
                    id<MTLTexture> hudTex = hudSwapchainImages[hudIndex];
                    [hudTex replaceRegion:MTLRegionMake2D(0, 0, HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT)
                              mipmapLevel:0
                                withBytes:pixels
                              bytesPerRow:rowPitch];
                    UnmapHud(hudRenderer);
                    hudSubmitted = true;
                }
                ReleaseHudSwapchainImage(hudSwapchain);
            }
        }

        // #1581 — publish what the quad pass OUGHT to produce, so the atlas
        // dump can be checked against arithmetic instead of against a feeling.
        //
        // Quad (A) is axis-aligned with the eye and lives in LOCAL — the same
        // space the projection layer's view poses are submitted in — so its
        // projected width is exactly
        //     px = size_m * tile_w_px / ((tan(fovR) - tan(fovL)) * d)
        // where d is the eye-to-quad distance along the eye's -Z. Everything
        // on the right-hand side is read from what the runtime just handed us
        // at xrLocateViews; nothing is assumed about the compositor's camera.
        // A compositor using the old hardcoded +-45 deg camera misses this by
        // 1.7-2.7x, which is the whole point of the check.
        if (g_quadTest && g_quadActive && viewCount >= 1 && g_renderW > 0) {
            static int quadExpectLogged = 0;
            if (g_frameCounter > 60 && quadExpectLogged < 2) {
                quadExpectLogged++;
                const float cw = (g_input.canvasWidthM > 0.01f) ? g_input.canvasWidthM : 0.44f;
                const float ch = (g_input.canvasHeightM > 0.01f) ? g_input.canvasHeightM : 0.24f;
                const float sizeA = kQuadFracA * ch;
                const XrVector3f qa = {kQuadAx * cw, kQuadAy * ch, kQuadAz * ch};

                LOG_INFO("[QUAD-EXPECT] canvas=%.4fx%.4f m  quadA size=%.4f m at LOCAL "
                         "(%.4f,%.4f,%.4f)",
                         cw, ch, sizeA, qa.x, qa.y, qa.z);

                for (uint32_t v = 0; v < viewCount && v < 8; v++) {
                    const XrPosef &e = views[v].pose;
                    XrQuaternionf inv = {-e.orientation.x, -e.orientation.y, -e.orientation.z,
                                         e.orientation.w};
                    float lx, ly, lz;
                    quat_rotate_vec3(inv, qa.x - e.position.x, qa.y - e.position.y,
                                     qa.z - e.position.z, &lx, &ly, &lz);
                    const float d = -lz;
                    const float tanL = tanf(views[v].fov.angleLeft);
                    const float tanR = tanf(views[v].fov.angleRight);
                    const float tanSpanX = tanR - tanL;
                    const float expectPx = (d > 0.001f && tanSpanX > 0.0001f)
                                               ? (sizeA * (float)g_renderW / (tanSpanX * d))
                                               : 0.0f;
                    // Tile-local x and y of the quad CENTRE, same derivation.
                    // y matters as much as x: the vertical mapping is where a
                    // Vulkan-vs-Metal/D3D clip-Y convention slip hides, and an
                    // asymmetric Kooima fov turns that slip into a large
                    // displacement rather than a no-op.
                    const float tanU = tanf(views[v].fov.angleUp);
                    const float tanD = tanf(views[v].fov.angleDown);
                    const float tanSpanY = tanU - tanD;
                    const float centrePx =
                        (d > 0.001f && tanSpanX > 0.0001f)
                            ? ((lx / d) - tanL) / tanSpanX * (float)g_renderW
                            : 0.0f;
                    const float centrePy =
                        (d > 0.001f && tanSpanY > 0.0001f)
                            ? (tanU - (ly / d)) / tanSpanY * (float)g_renderH
                            : 0.0f;
                    LOG_INFO("[QUAD-EXPECT] view=%u tile=%ux%u fovLRUD=(%.4f,%.4f,%.4f,%.4f) rad "
                             "eye=(%.4f,%.4f,%.4f) quadA_eyerel=(%.4f,%.4f,%.4f) d=%.4f m "
                             "tanSpanX=%.4f -> width %.1f px (%.1f%% of tile), centre (%.1f, %.1f) px",
                             v, g_renderW, g_renderH, views[v].fov.angleLeft,
                             views[v].fov.angleRight, views[v].fov.angleUp,
                             views[v].fov.angleDown, e.position.x, e.position.y, e.position.z,
                             lx, ly, lz, d, tanSpanX, expectPx,
                             100.0f * expectPx / (float)g_renderW, centrePx, centrePy);
                }
            }
        }

        // End frame: projection-only when HUD hidden; projection + window-space HUD otherwise.
        if (hudSubmitted) {
            float hudAR = (float)HUD_PIXEL_WIDTH / (float)HUD_PIXEL_HEIGHT;
            float windowAR = (g_windowW > 0 && g_windowH > 0)
                ? (float)g_windowW / (float)g_windowH : 1.0f;
            float fracW = HUD_WIDTH_FRACTION;
            float fracH = fracW * windowAR / hudAR;
            if (fracH > 1.0f) { fracH = 1.0f; fracW = hudAR / windowAR; }
            SubmitWindowSpaceHudFrame(
                app.session, app.localSpace, frameState.predictedDisplayTime,
                XR_ENVIRONMENT_BLEND_MODE_OPAQUE,
                projViews.data(), locatedCount,
                hudSwapchain, 0.0f, 0.0f, fracW, fracH, 0.0f);
        } else {
            XrCompositionLayerProjection projLayer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
            projLayer.space = app.localSpace;
            projLayer.viewCount = locatedCount;
            projLayer.views = projViews.data();

            // #439 cases 2/3/4: Local2D panel layers ride the normal layer
            // list after the projection layer (list order = stacking order).
            XrCompositionLayerLocal2DDXR panel1Layer = {
                (XrStructureType)XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR};
            XrCompositionLayerLocal2DDXR panel2Layer = {
                (XrStructureType)XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR};
            const XrCompositionLayerBaseHeader *layers[8] = {
                (XrCompositionLayerBaseHeader *)&projLayer};
            uint32_t layerCount = (rendered && frameState.shouldRender) ? 1 : 0;

            // #1581 — three quad layers, all on the one probe texture.
            XrCompositionLayerQuad quadA = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            XrCompositionLayerQuad quadB = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            XrCompositionLayerQuad quadC = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            // #1601 — must outlive the submission below, like quadA/B/C.
            XrCompositionLayerQuad quadArr[2] = {
                {XR_TYPE_COMPOSITION_LAYER_QUAD},
                {XR_TYPE_COMPOSITION_LAYER_QUAD}};
            if (layerCount > 0 && g_quadActive && g_quadSwapchain != XR_NULL_HANDLE) {
                XrSwapchainSubImage sub = {};
                sub.swapchain = g_quadSwapchain;
                sub.imageRect.offset = {0, 0};
                sub.imageRect.extent = {(int32_t)g_quadTexSize, (int32_t)g_quadTexSize};
                sub.imageArrayIndex = 0;

                // Everything is sized and placed in units of the CANVAS, not
                // in absolute metres: a 3D display's Kooima frustum is narrow
                // (this box: ~28 deg horizontal over a 0.44 x 0.24 m canvas)
                // and strongly off-axis vertically, so absolute-metre poses
                // that read fine on an HMD land off-tile here. Fractions of
                // the canvas keep all three quads inside both tiles on any
                // display, which is what makes the picture judgeable.
                const float cw = (g_input.canvasWidthM > 0.01f) ? g_input.canvasWidthM : 0.44f;
                const float ch = (g_input.canvasHeightM > 0.01f) ? g_input.canvasHeightM : 0.24f;

                // (A) LOCAL space, axis-aligned, both eyes, STRAIGHT alpha.
                // This is the measurement quad: LOCAL is the same space the
                // projection layer's view poses are submitted in, so the
                // expected projected width is exactly computable from
                // xrLocateViews (see [QUAD-EXPECT] above). Also the alpha and
                // stereo-disparity probe.
                //
                // BOTH bits (#1621). SOURCE_ALPHA_BIT alone is PREMULTIPLIED
                // under the finalised rule, and this probe texture's bytes are
                // STRAIGHT alpha — so the unpremultiplied bit is what makes
                // the label true and the composite predictable. Quad (C)
                // carries SOURCE_ALPHA alone and is the premultiplied case.
                quadA.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                                   XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
                quadA.space = app.localSpace;
                quadA.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                quadA.subImage = sub;
                quadA.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
                quadA.pose.position = {kQuadAx * cw, kQuadAy * ch, kQuadAz * ch};
                quadA.size = {kQuadFracA * ch, kQuadFracA * ch};
                layers[layerCount++] = (XrCompositionLayerBaseHeader *)&quadA;

                // (B) LOCAL space, yawed -15 deg about up, both eyes, and
                // deliberately WITHOUT the source-alpha bit — so it is an
                // OPAQUE_COVER (#1621): OpenXR 10.6.2 initialises an unflagged
                // layer's alpha to one, so this quad covers what is under it
                // in COLOUR AND ALPHA. Expect its half-alpha quadrant to be
                // fully opaque (no cube showing through) and its atlas alpha
                // to read 255 across the whole footprint — that is the
                // later-unflagged-layer half of the rule, and the thing a
                // "blend it premultiplied" reading gets wrong.
                const float halfYaw = -15.0f * 0.5f * (float)M_PI / 180.0f;
                quadB.layerFlags = 0;
                quadB.space = app.localSpace;
                quadB.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                quadB.subImage = sub;
                quadB.pose.orientation = {0.0f, sinf(halfYaw), 0.0f, cosf(halfYaw)};
                quadB.pose.position = {0.45f * cw, -0.29f * ch, -0.5f * ch};
                quadB.size = {kQuadFracB * ch, kQuadFracB * ch};
                layers[layerCount++] = (XrCompositionLayerBaseHeader *)&quadB;

                // (C) LEFT EYE ONLY — its absence from the right-hand tile is
                // the eye-visibility check. SOURCE_ALPHA_BIT alone, i.e.
                // PREMULTIPLIED (#1621): the third blend outcome, and the one
                // the old inverted mapping composited as straight.
                //
                // LOCAL, not VIEW, and that is a finding rather than a
                // preference: a VIEW-space layer pose comes out of
                // oxr_session_frame_end's handle_space HEAD-RELATIVE ("poses
                // in view space are already in the space the compositor
                // expects"), but every other layer pose — and the projection
                // view poses the camera is built from — is resolved into the
                // head xdev's TRACKING frame, in which the head sits ~1.6 m
                // up. So a VIEW-space quad lands ~1.6 m below everything else
                // and falls straight out of the frustum. Confirmed here with
                // the runtime's own layer dump. The D3D11 renderer has the
                // identical gap (it does not read
                // XRT_LAYER_COMPOSITION_VIEW_SPACE_BIT either), so this is a
                // pre-existing cross-backend space bug, not a #1581
                // regression, and it belongs with #1580's camera/space work.
                // Using VIEW here would test that bug instead of the quad pass.
                quadC.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                quadC.space = app.localSpace;
                quadC.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
                quadC.subImage = sub;
                quadC.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
                quadC.pose.position = {-0.379f * cw, -0.311f * ch, 0.0f};
                quadC.size = {kQuadFracC * ch, kQuadFracC * ch};
                layers[layerCount++] = (XrCompositionLayerBaseHeader *)&quadC;
            }
            // #1601 — the two array-slice quads. Same swapchain, same rect,
            // same flags, same size, same depth; the ONLY difference between
            // them is imageArrayIndex. Anything else that differed would give
            // a second explanation for a colour difference, which is the one
            // thing this probe must not have.
            if (layerCount > 0 && g_quadArrayActive &&
                g_quadArraySwapchain != XR_NULL_HANDLE) {
              const float cw =
                  (g_input.canvasWidthM > 0.01f) ? g_input.canvasWidthM : 0.44f;
              const float ch = (g_input.canvasHeightM > 0.01f)
                                   ? g_input.canvasHeightM
                                   : 0.24f;

              XrSwapchainSubImage asub = {};
              asub.swapchain = g_quadArraySwapchain;
              asub.imageRect.offset = {0, 0};
              asub.imageRect.extent = {(int32_t)kQuadArrayTexSize,
                                       (int32_t)kQuadArrayTexSize};

              const float edge = 0.30f * ch;
              for (uint32_t s = 0; s < 2; s++) {
                XrCompositionLayerQuad &q = quadArr[s];
                q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
                // OPAQUE_COVER: no blend flags, so nothing underneath can
                // tint the fill and the captured pixel IS the slice's
                // colour. Keeps the oracle a hue comparison, never an
                // alpha one (see the globals block on #425).
                q.layerFlags = 0;
                q.space = app.localSpace;
                q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                q.subImage = asub;
                q.subImage.imageArrayIndex = s;
                q.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
                // Side by side, centred, at the same depth as quad (A) so
                // both land well inside every tile.
                q.pose.position = {(s == 0 ? -0.20f : 0.20f) * cw, 0.30f * ch,
                                   kQuadAz * ch};
                q.size = {edge, edge};
                layers[layerCount++] = (XrCompositionLayerBaseHeader *)&q;
              }
            }
            if (layerCount > 0 && g_l2dActive && g_panel1.swapchain != XR_NULL_HANDLE) {
                panel1Layer.layerFlags = 0; // premultiplied bytes
                panel1Layer.subImage.swapchain = g_panel1.swapchain;
                panel1Layer.subImage.imageRect.offset = {0, 0};
                panel1Layer.subImage.imageRect.extent = {(int32_t)g_panel1.w, (int32_t)g_panel1.h};
                panel1Layer.subImage.imageArrayIndex = 0;
                panel1Layer.rect = g_panel1Rect;
                layers[layerCount++] = (XrCompositionLayerBaseHeader *)&panel1Layer;

                if (g_l2dPanel2 && g_panel2.swapchain != XR_NULL_HANDLE) {
                    panel2Layer.layerFlags = XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
                    panel2Layer.subImage.swapchain = g_panel2.swapchain;
                    panel2Layer.subImage.imageRect.offset = {0, 0};
                    panel2Layer.subImage.imageRect.extent = {(int32_t)g_panel2.w, (int32_t)g_panel2.h};
                    panel2Layer.subImage.imageArrayIndex = 0;
                    panel2Layer.rect = g_panel2Rect;
                    layers[layerCount++] = (XrCompositionLayerBaseHeader *)&panel2Layer;
                }
            }

            XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
            endInfo.displayTime = frameState.predictedDisplayTime;
            endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            endInfo.layerCount = layerCount;
            endInfo.layers = layers;

            const double tEnd0 = frameStats ? CFAbsoluteTimeGetCurrent() : 0.0;
            xrEndFrame(app.session, &endInfo);
            if (frameStats) {
                const double now = CFAbsoluteTimeGetCurrent();
                const double endMs = (now - tEnd0) * 1e3;
                fstats.end_ms += endMs;
                fstats.end_max_ms = endMs > fstats.end_max_ms ? endMs : fstats.end_max_ms;
                if (fstats.last_frame > 0) fstats.interval_ms += (now - fstats.last_frame) * 1e3;
                fstats.last_frame = now;
                if (++fstats.n == 300) {
                    LOG_INFO("frame stats (300 frames): interval %.3f ms, xrLocateViews %.3f ms, xrEndFrame %.3f ms "
                             "(max %.3f), view %ux%u, photo=%d measured=%d cursorInCanvas=%d",
                             fstats.interval_ms / 299.0, fstats.locate_ms / 300.0, fstats.end_ms / 300.0,
                             fstats.end_max_ms, g_renderW, g_renderH, (int)app.stereoPhoto,
                             (int)app.cursorDepthMeasured, (int)cursor.pointerInCanvas());
                    fstats = {};
                    fstats.last_frame = now;
                }
            }
        }

        g_frameCounter++;

        // Test knob: move the window once, at frame DXR_TEST_WINDOW_MOVE_FRAME
        // (default 300), to DXR_TEST_WINDOW_RECT2 — exercises a segment table
        // change (split -> single, or the reverse) in one run.
        {
            static long moveFrame = -2;
            if (moveFrame == -2) {
                const char *mf = getenv("DXR_TEST_WINDOW_MOVE_FRAME");
                moveFrame = getenv("DXR_TEST_WINDOW_RECT2") != nullptr ? (mf != nullptr ? atol(mf) : 300) : -1;
            }
            if (moveFrame >= 0 && g_frameCounter == moveFrame) {
                (void)ApplyTestWindowRect("DXR_TEST_WINDOW_RECT2");
            }
        }

        // Test knob (ADR-050, app-initiated move): DXR_TEST_APP_MOVE="F,dx,dy"
        // calls -setFrameOrigin: by (dx,dy) points (AppKit, bottom-up) at frame
        // F and then every 30 frames, 5 times — a move made OUTSIDE the
        // runtime's placement path, which the runtime must re-snap on its
        // next atomic present.
        {
            static long amFrame = -2;
            static double amDx = 0.0, amDy = 0.0;
            if (amFrame == -2) {
                amFrame = -1;
                const char *e = getenv("DXR_TEST_APP_MOVE");
                long f = 0;
                if (e != nullptr && sscanf(e, "%ld,%lf,%lf", &f, &amDx, &amDy) == 3 && f >= 0) {
                    amFrame = f;
                }
            }
            if (amFrame >= 0 && g_window != nil && (long)g_frameCounter >= amFrame &&
                ((long)g_frameCounter - amFrame) % 30 == 0 && ((long)g_frameCounter - amFrame) / 30 < 5) {
                NSPoint o = [g_window frame].origin;
                o.x += amDx;
                o.y += amDy;
                [g_window setFrameOrigin:o];
                LOG_INFO("DXR_TEST_APP_MOVE: frame %llu setFrameOrigin -> %.1f,%.1f",
                         (unsigned long long)g_frameCounter, o.x, o.y);
            }
        }

        // FPS tracking
        g_avgFrameTime = g_avgFrameTime * 0.95 + dt * 0.05;

        // Refresh cached HUD section strings (throttled). RenderHudAndMap is
        // called every frame the HUD is visible (above), but the wstring
        // content only changes a few times per second.
        g_hudUpdateTimer += dt;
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

            const char* sessionStateNames[] = {
                "UNKNOWN", "IDLE", "READY", "SYNCHRONIZED",
                "VISIBLE", "FOCUSED", "STOPPING", "LOSS_PENDING", "EXITING"};
            int stateIdx = (int)app.sessionState;
            const char* sessionStateName = (stateIdx >= 0 && stateIdx < 9)
                ? sessionStateNames[stateIdx] : "INVALID";

            char buf[512];
            snprintf(buf, sizeof(buf), "%s\nSession: %s",
                app.systemName, sessionStateName);
            g_hudSessionText = utf8ToW(buf);

            const char* outputModeName = (app.currentModeIndex < app.renderingModeCount)
                ? app.renderingModeNames[app.currentModeIndex] : "?";
            bool isReq = (app.currentModeIndex < app.renderingModeCount)
                ? app.renderingModeIsRequestable[app.currentModeIndex] : true;
            const char* lockSuffix = isReq ? "" : " [locked by workspace]";
            const char* kooimaMode = g_input.cameraMode
                ? "Camera-Centric [C=Toggle]" : "Display-Centric [C=Toggle]";
            snprintf(buf, sizeof(buf),
                "XR_DXR_cocoa_window_binding: %s (Metal)\nMode: %s (%s)%s\nKooima: %s",
                app.hasCocoaWindowBinding ? "ACTIVE" : "NOT AVAILABLE",
                outputModeName, display3D ? "3D" : "2D", lockSuffix, kooimaMode);
            g_hudModeText = utf8ToW(buf);

            double fps = (g_avgFrameTime > 0) ? 1.0 / g_avgFrameTime : 0;
            snprintf(buf, sizeof(buf), "FPS: %.0f  (%.1f ms)\nRender: %ux%u  Window: %ux%u",
                fps, g_avgFrameTime * 1000.0,
                g_renderW, g_renderH, g_windowW, g_windowH);
            g_hudPerfText = utf8ToW(buf);

            snprintf(buf, sizeof(buf),
                "Display: %.3f x %.3f m\nScale: %.2f x %.2f\nNominal: (%.3f, %.3f, %.3f)",
                app.displayWidthM, app.displayHeightM,
                app.recommendedViewScaleX, app.recommendedViewScaleY,
                app.nominalViewerX, app.nominalViewerY, app.nominalViewerZ);
            g_hudDisplayText = utf8ToW(buf);

            std::string eyeLines;
            for (uint32_t e = 0; e < app.eyeCount && e < 8; e++) {
                char line[128];
                snprintf(line, sizeof(line), "Eye[%u]: (%.3f, %.3f, %.3f)%s",
                    e, app.eyePositions[e][0], app.eyePositions[e][1], app.eyePositions[e][2],
                    (e + 1 < app.eyeCount && e + 1 < 8) ? "\n" : "");
                eyeLines += line;
            }
            g_hudEyeText = utf8ToW(eyeLines.c_str());

            const char* poseLabel = g_input.cameraMode ? "Virtual Camera" : "Virtual Display";
            snprintf(buf, sizeof(buf), "%s: (%.2f, %.2f, %.2f)",
                poseLabel, g_input.cameraPosX, g_input.cameraPosY, g_input.cameraPosZ);
            g_hudCameraText = utf8ToW(buf);

            const char* param1Label = g_input.cameraMode ? "Conv" : "Persp";
            const char* param2Label = g_input.cameraMode ? "Zoom" : "Scale";
            float param1Val = g_input.cameraMode
                ? g_input.viewParams.invConvergenceDistance : g_input.viewParams.perspectiveFactor;
            float param2Val = g_input.cameraMode
                ? g_input.viewParams.zoomFactor : g_input.viewParams.scaleFactor;
            char valueLine[96];
            if (g_input.cameraMode) {
                float tanHFOV = CAMERA_HALF_TAN_VFOV / g_input.viewParams.zoomFactor;
                snprintf(valueLine, sizeof(valueLine), "tanHFOV: %.3f", tanHFOV);
            } else {
                float m2v = (g_input.viewParams.virtualDisplayHeight > 0.0f && app.displayHeightM > 0.0f)
                    ? g_input.viewParams.virtualDisplayHeight / app.displayHeightM : 1.0f;
                snprintf(valueLine, sizeof(valueLine), "vHeight: %.3f  m2v: %.3f",
                    g_input.viewParams.virtualDisplayHeight, m2v);
            }
            snprintf(buf, sizeof(buf), "IPD: %.2f  Parallax: %.2f\n%s: %.2f  %s: %.2f\n%s",
                g_input.viewParams.ipdFactor, g_input.viewParams.parallaxFactor,
                param1Label, param1Val, param2Label, param2Val, valueLine);
            g_hudStereoText = utf8ToW(buf);

            const char* scrollHint = g_input.cameraMode ? "Scroll=Zoom" : "Scroll=Scale";
            const char* perspHint = g_input.cameraMode ? "Opt=Conv" : "Opt=Persp";
            char outputHint[32] = "";
            if (app.renderingModeCount > 1) {
                snprintf(outputHint, sizeof(outputHint), "  0-%u=Mode", app.renderingModeCount - 1);
            }
            snprintf(buf, sizeof(buf),
                "WASD/QE=Move  Drag=Look  Space=Reset\n"
                "%s  Shift=IPD  Ctrl=Parallax  %s\n"
                "V=Mode%s  Shift+Tab=HUD  ESC=Quit",
                scrollHint, perspHint, outputHint);
            g_hudHelpText = utf8ToW(buf);
        }
    }

    LOG_INFO("Shutting down...");

    if (hudReady) {
        CleanupHudRenderer(hudRenderer);
    }
    if (hudSwapchain.swapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(hudSwapchain.swapchain);
    }
    if (app.local3DZoneMask != XR_NULL_HANDLE && app.pfnDestroyLocal3DZoneMaskEXT != nullptr) {
        app.pfnDestroyLocal3DZoneMaskEXT(app.local3DZoneMask);
    }
    if (g_panel1.swapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(g_panel1.swapchain);
    }
    if (g_panel2.swapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(g_panel2.swapchain);
    }
    if (app.cursorSpriteSwapchain != XR_NULL_HANDLE)
        xrDestroySwapchain(app.cursorSpriteSwapchain);
    if (app.swapchain.swapchain)
        xrDestroySwapchain(app.swapchain.swapchain);
    CleanupHands();
    if (app.localSpace)
        xrDestroySpace(app.localSpace);
    if (app.viewSpace)
        xrDestroySpace(app.viewSpace);
    if (app.session)
        xrDestroySession(app.session);
    if (app.instance)
        xrDestroyInstance(app.instance);

    LOG_INFO("Clean shutdown complete");
    return 0;
}
