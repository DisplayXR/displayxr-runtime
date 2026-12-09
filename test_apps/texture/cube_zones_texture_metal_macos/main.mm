// Copyright 2026, DisplayXR
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Cube Zones TEXTURE Metal — XR_DXR_display_zones parity test (ADR-027), macOS leg
 *
 * PARITY TEST. This is cube_zones_metal_macos (the HANDLE-class display-zones
 * exerciser) converted to TEXTURE class. It proves that a texture app — one
 * that provides a shared IOSurface and presents that surface itself — receives
 * the FULL XR_DXR_display_zones multi-zone composite written back into its
 * shared IOSurface, byte-identical to what a handle app gets composited into
 * its window. The display-zones submission logic (the thing under test) is
 * unchanged from cube_zones_metal_macos.
 *
 * Texture-mode deltas from the handle app:
 *  - Creates a shared IOSurface sized to the worst-case atlas (same sizing as
 *    cube_texture_metal_macos) and chains it as
 *    XrCocoaWindowBindingCreateInfoDXR.sharedIOSurface on xrCreateSession.
 *  - The APP owns presentation: each frame it blits the IOSurface into its own
 *    CAMetalLayer drawable and presents (lifted from cube_texture_metal_macos).
 *    The runtime does NOT present.
 *  - When a zones frame is active the Metal compositor composites the full-
 *    window multi-zone super-atlas DIRECTLY into the shared IOSurface (the
 *    declared output rect is superseded by zones → full window), so NO
 *    xrSetSharedTextureOutputRectDXR / 2D-surround is needed for the zones
 *    path. The app simply binds the IOSurface, submits zones, presents.
 *  - Autonomous verification: it reads the IOSurface back to a PNG via
 *    stbi_write_png after a warmup gate (~frame 150) so the captured surface
 *    reflects what the texture app actually received (see DXR_TEXDUMP and the
 *    /tmp/dxr_atlas_trigger file-trigger below).
 *
 * Port of cube_zones_d3d11_win onto the cube_handle_metal_macos scaffold,
 * then converted to texture class from cube_texture_metal_macos.
 * Exercises the display-zones runtime path (N 3D zones + Local2D zones +
 * per-frame wish mask) end to end on the Metal native compositor:
 *
 *  - Zone A (zoneId=1, left)  : left half below the strip, identity display
 *    rig, spin phase 0, dark-red clear.
 *  - Zone B (zoneId=2, right) : right side, display rig with ipdFactor 0.6 +
 *    perspectiveFactor 0.5 (visibly different framing), spin phase +1.5 rad,
 *    SEMI-TRANSPARENT dark-blue clear (alpha 0.55, premultiplied) so the
 *    O-key overlap visibly alpha-overs zone A.
 *  - Local2D strip (top 25%)  : always on, filled once with a CPU-generated
 *    checker + amber label band.
 *
 * Rects are computed from the live window backing size at activation (the
 * D3D11 source app uses the same proportions of its fixed 1280x720 window).
 * Each zone owns ONE swapchain sized per xrGetDisplayZoneRecommendedViewSizeDXR,
 * horizontally tiled per view; each frame runs a zone-scoped locate
 * (XrDisplayZoneDXR + XrDisplayRigDXR chained on XrViewLocateInfo) and submits
 * [projA, projB, strip] with the SAME zone structs chained on the projections.
 *
 * Keys (zones mode):
 *  - M : cycle wish mode — 0 AUTO (no frame-end info) / 1 explicit Tier-2
 *        rects. (Tier-3 freeform render-target wish has no Metal binding —
 *        XrLocal3DZoneRenderTarget*EXT exists for D3D11/D3D12/VK only.)
 *  - O : toggle zone B between its home rect and a rect overlapping zone A
 *        (locate + submit always share the one rect variable).
 *  - F : cycle the runtime feather radius 0 / 16 / 32 px, chained as
 *        XrDisplayZoneFeatherDXR on ZONE A ONLY (#803) — zone B stays the
 *        hard-edged control so the per-zone opt-in is visible in one frame.
 *        While active, the app's own content-alpha edge fade is skipped so
 *        the on-screen ramp is purely the runtime's.
 *  - DXR_ZONES_VALIDATE=1 : chain XR_DISPLAY_ZONES_FRAME_END_VALIDATE_BIT_DXR
 *        on the frame-end info in every mode (one-shot runtime WARNs).
 *  - DXR_ZONES_FEATHER=<px> : preselect the F-key feather radius (headless
 *        launch — macOS key injection needs TCC permissions).
 *
 * When the runtime doesn't advertise XR_DXR_display_zones the app logs an
 * error once and keeps running as the plain single-projection cube
 * (graceful degrade — the whole base-app path is intact below).
 */

#import <Cocoa/Cocoa.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurface.h>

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
#include <vector>

#include <unistd.h>
#include <mach-o/dyld.h>

// stb_image implementation TU lives in displayxr::common (stb_image_impl_macos.cpp) — declarations only here (#396 W4).
#include "stb_image.h"
// stb_image_write is NOT exposed by displayxr::common's stb header; forward-
// declare the one entry point we need for the IOSurface readback dump (see the
// "macOS test-app pixels" guidance in CLAUDE.md + reference_macos_test_app_capture).
// The implementation is provided by displayxr::common's stb impl TU.
extern "C" int stbi_write_png(const char *filename, int w, int h, int comp,
                              const void *data, int stride_in_bytes);
#include "view_params.h"
#include "mode_switch.h" // dxr::ModeSwitch — smooth 2D<->3D disparity ramp (step() per frame)
#include "mode_switch_test_knob.h" // DXR_TEST_MODE_TOGGLE_S scripted toggles + ramp trace
#include "rig_mode.h"
#include "atlas_capture.h"
#include "xr_window_space_hud.h"
#include "hud_renderer_macos.h"
#include <openxr/XR_DXR_display_info.h>
#include <openxr/XR_DXR_local_3d_zone.h>
#include <openxr/XR_DXR_display_zones.h>
#include <openxr/XR_DXR_atlas_capture.h>
#include <openxr/XR_DXR_mcp_tools.h>
#include <openxr/XR_DXR_view_rig.h>
#include "dxr_view_config.h" // #1486 PRIMARY_MULTIVIEW_DXR opt-in
#include "dxr_worst_case.h"  // INV-4.2: size the swapchain once at the stated worst case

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

// --- Zone edge fade (content-alpha feather, ADR-027 rule 4) ---
//
// Fullscreen triangle drawn with the viewport set to ONE view tile; blend
// (zero, oneMinusSourceAlpha) on color AND alpha makes dst *= f, f ramping
// 0->1 over the first feather_px from the tile edge.

struct FadeUniforms {
    float2 tile_px;
    float feather_px;
    float pad;
};

struct FadeVertexOut {
    float4 position [[position]];
    float2 uv;
};

vertex FadeVertexOut fade_vertex(uint id [[vertex_id]])
{
    FadeVertexOut out;
    float2 uv = float2((id << 1) & 2, id & 2);
    out.position = float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
    out.uv = uv;
    return out;
}

fragment float4 fade_fragment(FadeVertexOut in [[stage_in]],
                              constant FadeUniforms &u [[buffer(0)]])
{
    float2 px = in.uv * u.tile_px;
    float d = min(min(px.x, u.tile_px.x - px.x), min(px.y, u.tile_px.y - px.y));
    float f = saturate(d / u.feather_px);
    // Blend (ZERO, INV_SRC_ALPHA): dst *= (1 - src.a) = f.
    return float4(0.0, 0.0, 0.0, 1.0 - f);
}

// --- Blit shader (fullscreen triangle sampling the shared IOSurface) ---
// Texture-mode present: the app reads the runtime-composited IOSurface back
// into its own CAMetalLayer drawable. Lifted from cube_texture_metal_macos.

struct BlitParams {
    float2 uv_scale;  // (regionW/surfaceW, regionH/surfaceH)
    float2 uv_offset; // (regionX/surfaceW, regionY/surfaceH)
};

struct BlitVertexOut {
    float4 position [[position]];
    float2 uv;
};

vertex BlitVertexOut blit_vertex(uint vid [[vertex_id]],
                                 constant BlitParams &params [[buffer(0)]])
{
    BlitVertexOut out;
    out.uv = float2((vid << 1) & 2, vid & 2);
    out.position = float4(out.uv * 2.0 - 1.0, 0.0, 1.0);
    out.uv.y = 1.0 - out.uv.y; // Flip Y for Metal
    out.uv = params.uv_offset + out.uv * params.uv_scale; // sample region of IOSurface
    return out;
}

fragment float4 blit_fragment(BlitVertexOut in [[stage_in]],
                                texture2d<float> tex [[texture(0)]],
                                sampler samp [[sampler(0)]])
{
    return tex.sample(samp, in.uv);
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

struct FadeUniforms {
    float tile_px[2];
    float feather_px;
    float pad;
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
    id<MTLRenderPipelineState> fadePipeline;   //!< zone content-alpha edge fade
    id<MTLRenderPipelineState> blitPipeline;   //!< texture-mode IOSurface -> drawable present
    id<MTLDepthStencilState>   depthState;
    id<MTLDepthStencilState>   depthOffState;  //!< fade pass: depth ignored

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

    // Zone edge-fade pipeline: fullscreen triangle, blend (zero, 1-srcAlpha)
    // on color AND alpha so dst *= f (premultiplied content fade).
    {
        MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = [r.shaderLibrary newFunctionWithName:@"fade_vertex"];
        desc.fragmentFunction = [r.shaderLibrary newFunctionWithName:@"fade_fragment"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
        desc.colorAttachments[0].blendingEnabled = YES;
        desc.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorZero;
        desc.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        desc.colorAttachments[0].rgbBlendOperation = MTLBlendOperationAdd;
        desc.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorZero;
        desc.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
        desc.colorAttachments[0].alphaBlendOperation = MTLBlendOperationAdd;
        desc.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;

        r.fadePipeline = [r.device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!r.fadePipeline) {
            LOG_ERROR("Fade pipeline creation failed: %s", error.localizedDescription.UTF8String);
            return false;
        }
    }

    // Texture-mode blit pipeline: present the runtime-composited IOSurface
    // into the app's own CAMetalLayer drawable.
    {
        MTLRenderPipelineDescriptor *desc = [[MTLRenderPipelineDescriptor alloc] init];
        desc.vertexFunction = [r.shaderLibrary newFunctionWithName:@"blit_vertex"];
        desc.fragmentFunction = [r.shaderLibrary newFunctionWithName:@"blit_fragment"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;

        r.blitPipeline = [r.device newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!r.blitPipeline) {
            LOG_ERROR("Blit pipeline creation failed: %s", error.localizedDescription.UTF8String);
            return false;
        }
    }

    // Depth stencil state
    {
        MTLDepthStencilDescriptor *desc = [[MTLDepthStencilDescriptor alloc] init];
        desc.depthCompareFunction = MTLCompareFunctionLess;
        desc.depthWriteEnabled = YES;
        r.depthState = [r.device newDepthStencilStateWithDescriptor:desc];
    }
    {
        MTLDepthStencilDescriptor *desc = [[MTLDepthStencilDescriptor alloc] init];
        desc.depthCompareFunction = MTLCompareFunctionAlways;
        desc.depthWriteEnabled = NO;
        r.depthOffState = [r.device newDepthStencilStateWithDescriptor:desc];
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

static void RenderScene(MetalRenderer &r, id<MTLTexture> target,
                         const EyeRenderParams *eyes, int eyeCount)
{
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
    rpd.depthAttachment.texture = r.depthTexture;
    rpd.depthAttachment.loadAction = MTLLoadActionClear;
    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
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
            const float cubeSize = 0.06f;
            const float cubeHeight = cubeSize / 2.0f;
            float model[16], rotation[16], translation[16], scale[16], tmp[16];
            mat4_scaling(scale, cubeSize);
            mat4_rotation_y(rotation, r.cubeRotation);
            mat4_translation(translation, 0.0f, cubeHeight, 0.0f);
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
    }

    [enc endEncoding];

    [cmdBuf commit];
    [cmdBuf waitUntilCompleted];
}

// ============================================================================
// Texture-mode shared IOSurface (lifted from cube_texture_metal_macos)
// ============================================================================
//
// The app provides a shared IOSurface as the runtime's render/composite
// target (chained as XrCocoaWindowBindingCreateInfoDXR.sharedIOSurface). For
// the zones path the runtime composites the full-window multi-zone super-atlas
// DIRECTLY into this surface (the declared output rect is superseded by zones),
// so the app just presents the whole surface region. No 2D surround needed.

static IOSurfaceRef g_ioSurface = NULL;
static id<MTLTexture> g_ioSurfaceReadTexture = nil;  //!< blit-source view of g_ioSurface
static uint32_t g_ioSurfaceWidth = 1920;
static uint32_t g_ioSurfaceHeight = 1080;

// Blit params struct mirrored on the CPU side (must match the MSL BlitParams).
struct BlitParams {
    float uv_scale[2];
    float uv_offset[2];
};

// Autonomous-verification dump path (DXR_TEXDUMP). "1" or empty-but-present →
// default /tmp/zones_texture_readback.png; any other value is the literal path;
// unset → no auto-dump (the /tmp/dxr_atlas_trigger file-trigger still works).
static std::string g_texDumpPath;
static bool g_texDumpEnabled = false;
static bool g_texDumpDone = false;          //!< one-shot at the warmup frame gate
static const long kTexDumpFrame = 150;      //!< matches the macOS capture convention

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
};
// Cube test apps start with the WSUI HUD hidden — it skews perf comparisons
// against HUD-less apps (avatar, Unity). Shift+Tab shows it when wanted.
static InputState g_input = [] { InputState s; s.hudVisible = false; return s; }();
// Smooth 2D<->3D transition (displayxr-common mode_switch.h): a normalised
// 0..1 disparity scale applied to every rig's ipdFactor (see the main loop).
static dxr::ModeSwitch g_modeSwitch;
static float g_modeRamp = 1.0f;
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
static long g_frameCounter = 0;
static const int g_l2dActivationFrame = 10;
static uint32_t g_renderW = 0, g_renderH = 0;

// ============================================================================
// XR_DXR_display_zones state (ADR-027)
// ============================================================================

static const uint32_t kNumZones = 2;

// Per-zone rig framing for the test: virtual display height in app units
// (shared by both zones; the cube is 0.06 m tall).
static const float kZoneVirtualDisplayHeight = 0.30f;

struct DisplayZone {
    uint32_t zoneId = 0;
    XrRect2Di rect = {};            //!< client-window (backing) pixels; locate AND submit use this one variable
    float ipdFactor = 1.0f;
    float perspectiveFactor = 1.0f;
    float spinPhase = 0.0f;         //!< added to the shared cube rotation for this zone
    float clearColor[4] = {0.0f, 0.0f, 0.0f, 1.0f}; //!< premultiplied RGBA — zone blends are
                                                    //!< expressed through content alpha (ADR-027)
    XrSwapchain swapchain = XR_NULL_HANDLE;
    int64_t format = 0;
    uint32_t tileW = 0;             //!< per-view tile width (= recommended view width)
    uint32_t tileH = 0;             //!< per-view tile height
    uint32_t tileCount = 0;         //!< view tiles in the horizontally tiled swapchain
    std::vector<id<MTLTexture>> images;
    id<MTLTexture> depthTex = nil;  //!< per-zone depth (sizes differ between zones)
};
static DisplayZone g_zonesArr[kNumZones];

// Rects are resolved from the live window backing size at activation, using
// the same proportions as the D3D11 source app's fixed 1280x720 window:
// strip = top 25%, zone A = left half below the strip, zone B home / overlap
// per the {700,180,520,360} / {400,300,520,360} fractions.
static XrRect2Di g_zoneARect, g_zoneBRect, g_zoneBOverlapRect, g_stripRect;
static bool g_zoneBOverlap = false;

// Local2D strip (always on in zones mode; filled once via CPU upload).
struct StripLayer {
    XrSwapchain swapchain = XR_NULL_HANDLE;
    uint32_t w = 0, h = 0;
};
static StripLayer g_strip;

// Zones activation: created a few frames in, once the session runs.
static bool g_zonesActive = false;
static bool g_zonesAttempted = false;
static const long kZonesActivationFrame = 10;

// Wish modes (M key): 0 AUTO, 1 explicit Tier-2 rects. Tier-3 (freeform
// render-target mask) has no Metal binding struct — not reachable here.
// DXR_ZONES_WISH_MODE / DXR_ZONES_OVERLAP preselect the M / O key states
// for headless validation (macOS key injection needs TCC permissions).
static int g_wishMode = 0;

// Edge-triggered key requests (set in PumpMacOSEvents, consumed in the loop).
static bool g_wishModeCycleRequested = false;
static bool g_overlapToggleRequested = false;
static bool g_featherCycleRequested = false;

// Runtime feather radius (F key / DXR_ZONES_FEATHER), applied to zone A only
// (#803 per-zone opt-in; zone B is the hard-edged control). 0 = off.
static float g_featherPx = 0.0f;

// XR_DXR_display_zones harness.
static bool g_hasDisplayZonesExt = false;
static PFN_xrGetDisplayZoneCapabilitiesDXR g_pfnGetZoneCaps = nullptr;
static PFN_xrGetDisplayZoneRecommendedViewSizeDXR g_pfnGetZoneViewSize = nullptr;

// DXR_ZONES_VALIDATE=1 — chain the validate bit on every frame-end info.
static bool ZonesValidateEnabled() {
    static const bool e = []() {
        const char* v = getenv("DXR_ZONES_VALIDATE");
        return v != nullptr && *v == '1';
    }();
    return e;
}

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

static bool CreateMacOSWindow(uint32_t width, uint32_t height, int32_t screenLeft, int32_t screenTop)
{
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
        NSRect frame = NSMakeRect(100, 100, width, height);
        NSScreen *primary = [NSScreen screens].firstObject;
        if (primary != nil) {
            CGFloat topY = primary.frame.size.height - (CGFloat)screenTop;
            frame = NSMakeRect((CGFloat)screenLeft, topY - (CGFloat)height, width, height);
        }
        NSUInteger style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                           NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable;

        g_window = [[NSWindow alloc] initWithContentRect:frame
                                               styleMask:style
                                                 backing:NSBackingStoreBuffered
                                                   defer:NO];

        [g_window setTitle:@"Metal Cube Zones TEXTURE — XR_DXR_display_zones parity"];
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
        [g_window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];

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
// Texture-mode IOSurface: create, present (blit to drawable), readback dump
// ============================================================================

static bool CreateIOSurface(uint32_t width, uint32_t height, id<MTLDevice> device)
{
    NSDictionary *props = @{
        (id)kIOSurfaceWidth:       @(width),
        (id)kIOSurfaceHeight:      @(height),
        (id)kIOSurfaceBytesPerElement: @(4),
        (id)kIOSurfacePixelFormat: @((uint32_t)'BGRA'),
    };

    g_ioSurface = IOSurfaceCreate((CFDictionaryRef)props);
    if (g_ioSurface == NULL) {
        LOG_ERROR("Failed to create IOSurface (%ux%u)", width, height);
        return false;
    }

    g_ioSurfaceWidth = width;
    g_ioSurfaceHeight = height;

    // Read-only texture view for blitting the IOSurface to the app's drawable.
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:width
                                                                                   height:height
                                                                                mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModeShared;
    g_ioSurfaceReadTexture = [device newTextureWithDescriptor:desc
                                                    iosurface:g_ioSurface
                                                        plane:0];
    if (g_ioSurfaceReadTexture == nil) {
        LOG_ERROR("Failed to create read texture from IOSurface");
        CFRelease(g_ioSurface);
        g_ioSurface = NULL;
        return false;
    }

    LOG_INFO("Created shared IOSurface: %ux%u, BGRA8, id=%u", width, height,
             IOSurfaceGetID(g_ioSurface));
    return true;
}

// Present: blit the runtime-composited IOSurface into the app's own
// CAMetalLayer drawable. For the zones path the whole window region of the
// surface carries the multi-zone composite (output rect superseded by zones),
// so we present the full window region (clamped to the worst-case surface).
static void BlitIOSurfaceToDrawable(MetalRenderer &r, CAMetalLayer *metalLayer)
{
    // CAMetalLayer needs a device + format to vend drawables. The zones
    // CreateMacOSWindow doesn't set them (the handle app never presents
    // itself), so configure lazily on first present.
    if (metalLayer.device == nil) {
        metalLayer.device = r.device;
        metalLayer.pixelFormat = MTLPixelFormatBGRA8Unorm;
    }

    id<CAMetalDrawable> drawable = [metalLayer nextDrawable];
    if (drawable == nil) return;

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = drawable.texture;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.08, 0.1, 1.0);

    id<MTLCommandBuffer> cmdBuf = [r.commandQueue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cmdBuf renderCommandEncoderWithDescriptor:rpd];

    if (g_ioSurfaceReadTexture != nil) {
        float drawW = (float)drawable.texture.width;
        float drawH = (float)drawable.texture.height;
        float ioW = (float)g_ioSurfaceWidth;
        float ioH = (float)g_ioSurfaceHeight;

        // Full window region, clamped to the worst-case IOSurface. The zones
        // composite fills the window rect, so present it whole (top-left
        // anchored, 1:1).
        float vpW = (drawW < ioW) ? drawW : ioW;
        float vpH = (drawH < ioH) ? drawH : ioH;
        BlitParams blitParams = {
            { (ioW > 0) ? vpW / ioW : 1.0f, (ioH > 0) ? vpH / ioH : 1.0f },
            { 0.0f, 0.0f }
        };

        MTLViewport vp = {0.0, 0.0, (double)vpW, (double)vpH, 0.0, 1.0};
        [enc setViewport:vp];
        [enc setRenderPipelineState:r.blitPipeline];
        [enc setVertexBytes:&blitParams length:sizeof(blitParams) atIndex:0];
        [enc setFragmentTexture:g_ioSurfaceReadTexture atIndex:0];
        [enc setFragmentSamplerState:r.sampler atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }

    [enc endEncoding];
    [cmdBuf presentDrawable:drawable];
    [cmdBuf commit];
}

// Autonomous verification: read the shared IOSurface back to a PNG. This is
// the key proof — it captures exactly what the TEXTURE APP received in its
// shared surface (the full multi-zone composite the runtime wrote back). The
// IOSurface is BGRA8; stbi_write_png wants RGBA, so swizzle B<->R on copy.
static void DumpIOSurfaceToPNG(const char *path)
{
    if (g_ioSurface == NULL || path == NULL || path[0] == '\0') return;

    IOSurfaceLock(g_ioSurface, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(g_ioSurface);
    size_t srcStride = IOSurfaceGetBytesPerRow(g_ioSurface);
    uint32_t w = g_ioSurfaceWidth;
    uint32_t h = g_ioSurfaceHeight;
    if (base == NULL || w == 0 || h == 0) {
        IOSurfaceUnlock(g_ioSurface, kIOSurfaceLockReadOnly, NULL);
        LOG_WARN("TEXTURE READBACK: IOSurface base/dims unavailable — skipped");
        return;
    }

    std::vector<uint8_t> rgba((size_t)w * h * 4);
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *srow = base + (size_t)y * srcStride;
        uint8_t *drow = rgba.data() + (size_t)y * w * 4;
        for (uint32_t x = 0; x < w; x++) {
            const uint8_t *sp = srow + (size_t)x * 4; // B,G,R,A
            uint8_t *dp = drow + (size_t)x * 4;        // R,G,B,A
            dp[0] = sp[2];
            dp[1] = sp[1];
            dp[2] = sp[0];
            dp[3] = sp[3];
        }
    }
    IOSurfaceUnlock(g_ioSurface, kIOSurfaceLockReadOnly, NULL);

    int ok = stbi_write_png(path, (int)w, (int)h, 4, rgba.data(), (int)(w * 4));
    if (ok) {
        LOG_WARN("TEXTURE READBACK DUMPED: %s", path);
    } else {
        LOG_WARN("TEXTURE READBACK FAILED to write: %s", path);
    }
}

// Per-frame texture-mode tail: present the IOSurface the runtime composited
// into (app owns presentation) and run autonomous verification. Two dump
// paths, both reading the IOSurface back AFTER the present so they capture
// exactly what the texture app received:
//   - DXR_TEXDUMP: one-shot at the warmup frame gate (~frame 150).
//   - /tmp/dxr_atlas_trigger: the macOS file-trigger convention (touch it to
//     dump on demand to /tmp/dxr_atlas.png).
static void PresentAndMaybeDump(MetalRenderer &renderer)
{
    CAMetalLayer *metalLayer = (CAMetalLayer *)[g_metalView layer];
    if (metalLayer) {
        BlitIOSurfaceToDrawable(renderer, metalLayer);
    }

    // One-shot DXR_TEXDUMP at the warmup gate (HUD/zones are active by then).
    if (g_texDumpEnabled && !g_texDumpDone && g_frameCounter >= kTexDumpFrame) {
        g_texDumpDone = true;
        DumpIOSurfaceToPNG(g_texDumpPath.c_str());
    }

    // On-demand file-trigger convention (matches the macOS atlas trigger).
    if (access("/tmp/dxr_atlas_trigger", F_OK) == 0) {
        unlink("/tmp/dxr_atlas_trigger");
        DumpIOSurfaceToPNG("/tmp/dxr_atlas.png");
    }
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
                    g_input.viewParams.ipdFactor *= factor;
                    if (g_input.viewParams.ipdFactor < 0.0f) g_input.viewParams.ipdFactor = 0.0f;
                    if (g_input.viewParams.ipdFactor > 1.0f) g_input.viewParams.ipdFactor = 1.0f;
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
                    else if (ch == 'm' && !isRepeat) {
                        g_wishModeCycleRequested = true;
                    }
                    else if (ch == 'o' && !isRepeat) {
                        g_overlapToggleRequested = true;
                    }
                    else if (ch == 'f' && !isRepeat) {
                        g_featherCycleRequested = true;
                    }
                    else if ((ch == 'i' || ch == 'I') && !isRepeat) {
                        g_input.captureAtlasRequested = true;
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
    bool isEyeTracking;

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
        if (strcmp(e.extensionName, XR_DXR_VIEW_RIG_EXTENSION_NAME) == 0)
            app.hasViewRigExt = true;
        if (strcmp(e.extensionName, XR_DXR_DISPLAY_ZONES_EXTENSION_NAME) == 0)
            g_hasDisplayZonesExt = true;
    }

    // XR_DXR_display_zones composes XR_DXR_local_3d_zone + XR_DXR_view_rig —
    // it is only usable when both prerequisites are also available.
    if (g_hasDisplayZonesExt && (!app.hasLocal3DZoneExt || !app.hasViewRigExt)) {
        LOG_ERROR("XR_DXR_display_zones advertised without its prerequisites "
                  "(local_3d_zone=%d view_rig=%d) — zones path disabled",
                  (int)app.hasLocal3DZoneExt, (int)app.hasViewRigExt);
        g_hasDisplayZonesExt = false;
    }
    if (!g_hasDisplayZonesExt) {
        LOG_ERROR("XR_DXR_display_zones NOT available — running as plain single-projection cube");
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
    if (g_hasDisplayZonesExt) {
        enabledExts.push_back(XR_DXR_DISPLAY_ZONES_EXTENSION_NAME);
    }

    XrInstanceCreateInfo createInfo = {XR_TYPE_INSTANCE_CREATE_INFO};
    strncpy(createInfo.applicationInfo.applicationName, "MetalCubeZonesTextureOpenXR",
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
        if (app.hasDisplayInfoExt) {
            sysProps.next = &displayInfo;
            displayInfo.next = &desktopPos;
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
        if (g_hasDisplayZonesExt) {
            xrGetInstanceProcAddr(app.instance, "xrGetDisplayZoneCapabilitiesDXR",
                (PFN_xrVoidFunction*)&g_pfnGetZoneCaps);
            xrGetInstanceProcAddr(app.instance, "xrGetDisplayZoneRecommendedViewSizeDXR",
                (PFN_xrVoidFunction*)&g_pfnGetZoneViewSize);
            if (g_pfnGetZoneCaps == nullptr || g_pfnGetZoneViewSize == nullptr) {
                LOG_ERROR("XR_DXR_display_zones entry points unresolved — zones path disabled");
                g_hasDisplayZonesExt = false;
            }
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
    // TEXTURE-MODE MARKER: hand the runtime our shared IOSurface so it
    // composites into it (the runtime does NOT present — the app does). The
    // real NSView is still passed for DP screen-space position tracking, as in
    // cube_texture_metal_macos. The IOSurface is created before xrCreateSession
    // in main().
    cocoaBinding.sharedIOSurface = (void *)g_ioSurface;
    LOG_INFO("Texture mode: chaining sharedIOSurface=%p with viewHandle=%p",
             (void *)g_ioSurface, cocoaBinding.viewHandle);

    // Transparent-background mode (spec v5) — DEFAULT ON for the zones demo:
    // zones alpha-composite against the desktop by design (translucent zone
    // backgrounds, content-alpha edge fades, transparent unzoned regions).
    // Opt out with DISPLAYXR_TRANSPARENT_BG=0.
    {
        const char *e = getenv("DISPLAYXR_TRANSPARENT_BG");
        if (e == nullptr || *e != '0') {
            cocoaBinding.transparentBackgroundEnabled = XR_TRUE;
            // Make our app-owned NSWindow non-opaque too — the runtime only
            // configures the CAMetalLayer it presents into for app-provided
            // views; the NSWindow alpha is the app's responsibility.
            if (g_metalView != nil && g_metalView.window != nil) {
                [g_metalView.window setOpaque:NO];
                [g_metalView.window setBackgroundColor:[NSColor clearColor]];
            }
            LOG_INFO("Transparent background ENABLED (zones default; DISPLAYXR_TRANSPARENT_BG=0 to opt out)");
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

    // XR_DXR_mcp_tools: declare identity + register agent tools. The appId
    // MUST match `id` in displayxr/cube_zones_texture_metal_macos.displayxr.json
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
            strncpy(mcpAppInfo.appId, "cube-zones-texture-metal", sizeof(mcpAppInfo.appId) - 1);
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
// XR_DXR_display_zones helpers (ADR-027) — port of cube_zones_d3d11_win
// ============================================================================

static const float kZoneEdgeFadePx = 16.0f;

// Create the always-on Local2D strip swapchain and fill it once (static
// content: acquire/fill/release once; the layer references the released image
// every frame). Checker + a solid amber label band; OPAQUE alpha throughout.
static bool CreateAndFillStrip(AppXrSession &app)
{
    const uint32_t w = (uint32_t)g_stripRect.extent.width;
    const uint32_t h = (uint32_t)g_stripRect.extent.height;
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
    if (XR_FAILED(xrCreateSwapchain(app.session, &sci, &g_strip.swapchain))) {
        LOG_ERROR("[zones] strip: xrCreateSwapchain failed");
        return false;
    }
    g_strip.w = w;
    g_strip.h = h;

    uint32_t n = 0;
    xrEnumerateSwapchainImages(g_strip.swapchain, 0, &n, nullptr);
    std::vector<XrSwapchainImageMetalKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR});
    if (n == 0 || XR_FAILED(xrEnumerateSwapchainImages(g_strip.swapchain, n, &n,
                                                       (XrSwapchainImageBaseHeader *)imgs.data()))) {
        LOG_ERROR("[zones] strip: xrEnumerateSwapchainImages failed");
        return false;
    }

    XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    uint32_t idx = 0;
    if (XR_FAILED(xrAcquireSwapchainImage(g_strip.swapchain, &ai, &idx))) {
        return false;
    }
    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    xrWaitSwapchainImage(g_strip.swapchain, &wi);

    // Same content as the D3D11 source app, with the checker cell and amber
    // label band scaled to the backing-pixel strip size (the source strip is
    // 1280x180 logical px).
    const uint32_t cell = (h * 24 / 180) > 8 ? (h * 24 / 180) : 8;
    const uint32_t lx0 = w * 40 / 1280, lx1 = w * 360 / 1280;
    const uint32_t ly0 = h * 70 / 180, ly1 = h * 110 / 180;
    size_t stride = (size_t)w * 4; // BGRA8
    std::vector<uint8_t> buf(stride * h);
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *row = buf.data() + (size_t)y * stride;
        for (uint32_t x = 0; x < w; x++) {
            uint8_t *px = row + (size_t)x * 4; // B,G,R,A
            bool label = (x >= lx0 && x < lx1 && y >= ly0 && y < ly1);
            if (label) {
                px[0] = 0;   // B
                px[1] = 170; // G
                px[2] = 255; // R
                px[3] = 255;
            } else {
                bool check = (((x / cell) + (y / cell)) & 1) != 0;
                uint8_t v = check ? 210 : 60;
                px[0] = v;
                px[1] = v;
                px[2] = v;
                px[3] = 255;
            }
        }
    }
    id<MTLTexture> tex = (__bridge id<MTLTexture>)imgs[idx].texture;
    [tex replaceRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0 withBytes:buf.data() bytesPerRow:stride];

    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(g_strip.swapchain, &ri);
    return true;
}

// Create one zone's swapchain, sized per xrGetDisplayZoneRecommendedViewSizeDXR,
// horizontally tiled per view. The per-zone depth texture is created lazily by
// the render (zone sizes differ, so the shared renderer depth would ping-pong).
static bool CreateZoneResources(AppXrSession &app, DisplayZone &z, uint32_t viewCount)
{
    XrExtent2Di rec = {};
    XrResult r = g_pfnGetZoneViewSize(app.session, &z.rect, &rec);
    if (XR_FAILED(r) || rec.width <= 0 || rec.height <= 0) {
        LOG_ERROR("[zones] zone %u: xrGetDisplayZoneRecommendedViewSizeDXR failed (0x%x, %dx%d)",
                  z.zoneId, (unsigned)r, rec.width, rec.height);
        return false;
    }
    z.tileW = (uint32_t)rec.width;
    z.tileH = (uint32_t)rec.height;
    z.tileCount = viewCount;
    z.format = app.swapchain.format; // same encoding as the main projection swapchain

    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sci.format = z.format;
    sci.sampleCount = 1;
    sci.width = z.tileW * z.tileCount;
    sci.height = z.tileH;
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;
    if (XR_FAILED(xrCreateSwapchain(app.session, &sci, &z.swapchain))) {
        LOG_ERROR("[zones] zone %u: xrCreateSwapchain failed (%ux%u)", z.zoneId, sci.width, sci.height);
        return false;
    }

    uint32_t n = 0;
    xrEnumerateSwapchainImages(z.swapchain, 0, &n, nullptr);
    std::vector<XrSwapchainImageMetalKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_METAL_KHR});
    if (n == 0 || XR_FAILED(xrEnumerateSwapchainImages(z.swapchain, n, &n,
                                                       (XrSwapchainImageBaseHeader *)imgs.data()))) {
        LOG_ERROR("[zones] zone %u: xrEnumerateSwapchainImages failed", z.zoneId);
        return false;
    }
    z.images.resize(n);
    for (uint32_t i = 0; i < n; i++) {
        z.images[i] = AppRenderTarget((__bridge id<MTLTexture>)imgs[i].texture); // same format as the main swapchain
    }

    LOG_INFO("[zones] zone %u: rect %d,%d %dx%d -> swapchain %ux%u (%u tiles of %ux%u)",
             z.zoneId, z.rect.offset.x, z.rect.offset.y, z.rect.extent.width, z.rect.extent.height,
             z.tileW * z.tileCount, z.tileH, z.tileCount, z.tileW, z.tileH);
    return true;
}

static void ApplyWishAuthoring(AppXrSession &app);
static const char* WishModeName(int mode);

// One-time zones activation: capabilities check + per-zone swapchains + strip.
// On any failure the zones path is permanently disabled (plain fallback).
static void TryActivateZones(AppXrSession &app)
{
    // Rects are resolved from the live window backing size — retry next frame
    // if the window metrics haven't settled yet.
    const int32_t W = (int32_t)g_windowW;
    const int32_t H = (int32_t)g_windowH;
    if (W <= 0 || H <= 0) {
        return;
    }
    g_zonesAttempted = true;

    XrDisplayZoneCapabilitiesDXR caps = {XR_TYPE_DISPLAY_ZONE_CAPABILITIES_DXR};
    XrResult r = g_pfnGetZoneCaps(app.session, &caps);
    if (XR_FAILED(r) || !caps.supported) {
        LOG_ERROR("[zones] xrGetDisplayZoneCapabilitiesDXR: rc=0x%x supported=%d — zones path disabled",
                  (unsigned)r, (int)caps.supported);
        g_hasDisplayZonesExt = false;
        return;
    }
    if (caps.maxZones3D < kNumZones) {
        LOG_ERROR("[zones] maxZones3D=%u < %u — zones path disabled", caps.maxZones3D, kNumZones);
        g_hasDisplayZonesExt = false;
        return;
    }
    LOG_INFO("[zones] capabilities: supported=1 maxZones3D=%u", caps.maxZones3D);

    // D3D11 source-app proportions of its 1280x720 window, applied to the
    // live backing size.
    g_stripRect        = {{0, 0}, {W, H / 4}};
    g_zoneARect        = {{0, H / 4}, {W / 2, H * 3 / 4}};
    g_zoneBRect        = {{W * 700 / 1280, H / 4}, {W * 520 / 1280, H / 2}};
    g_zoneBOverlapRect = {{W * 400 / 1280, H * 300 / 720}, {W * 520 / 1280, H / 2}};

    // Zones share the session's view COUNT (display modes are session-global);
    // only per-view dimensions vary by rect.
    uint32_t viewCount = 2;
    if (app.renderingModeCount > 0 && app.currentModeIndex < app.renderingModeCount) {
        viewCount = app.renderingModeViewCounts[app.currentModeIndex];
    }
    if (viewCount < 1) viewCount = 1;
    if (viewCount > 8) viewCount = 8;

    // Zone A: left, below the strip. Identity rig, phase 0, dark-red clear.
    g_zonesArr[0].zoneId = 1;
    g_zonesArr[0].rect = g_zoneARect;
    g_zonesArr[0].ipdFactor = 1.0f;
    g_zonesArr[0].perspectiveFactor = 1.0f;
    g_zonesArr[0].spinPhase = 0.0f;
    g_zonesArr[0].clearColor[0] = 0.15f;
    g_zonesArr[0].clearColor[1] = 0.03f;
    g_zonesArr[0].clearColor[2] = 0.03f;
    g_zonesArr[0].clearColor[3] = 1.0f;

    // Zone B: right. Reduced view spread + flattened perspective (visibly
    // different framing), phase +1.5 rad, SEMI-TRANSPARENT dark-blue clear
    // (premultiplied, alpha 0.55): zones composite alpha-over in layer-list
    // order with blends expressed through CONTENT alpha (ADR-027 rule 4) —
    // an opaque background would make the overlap a plain replacement. The
    // cube itself stays opaque; the background lets zone A (and the desktop,
    // when not overlapping) show through.
    g_zonesArr[1].zoneId = 2;
    g_zonesArr[1].rect = g_zoneBOverlap ? g_zoneBOverlapRect : g_zoneBRect;
    g_zonesArr[1].ipdFactor = 0.6f;
    g_zonesArr[1].perspectiveFactor = 0.5f;
    g_zonesArr[1].spinPhase = 1.5f;
    g_zonesArr[1].clearColor[0] = 0.03f * 0.55f;
    g_zonesArr[1].clearColor[1] = 0.03f * 0.55f;
    g_zonesArr[1].clearColor[2] = 0.15f * 0.55f;
    g_zonesArr[1].clearColor[3] = 0.55f;

    for (uint32_t zi = 0; zi < kNumZones; zi++) {
        if (!CreateZoneResources(app, g_zonesArr[zi], viewCount)) {
            g_hasDisplayZonesExt = false;
            return;
        }
    }

    if (!CreateAndFillStrip(app)) {
        g_hasDisplayZonesExt = false;
        return;
    }

    g_zonesActive = true;
    g_input.hudVisible = false; // keep the layer list zones-only
    if (g_wishMode == 1) {
        // DXR_ZONES_WISH_MODE=1 preselected the explicit Tier-2 wish —
        // author it now that the rects are resolved.
        ApplyWishAuthoring(app);
    }
    LOG_INFO("[zones] ACTIVE: zone A %d,%d %dx%d + zone B %d,%d %dx%d + strip %d,%d %dx%d "
             "(views=%u, wish mode %d %s, validate=%d) — M=wish mode, O=overlap toggle",
             g_zoneARect.offset.x, g_zoneARect.offset.y, g_zoneARect.extent.width, g_zoneARect.extent.height,
             g_zonesArr[1].rect.offset.x, g_zonesArr[1].rect.offset.y,
             g_zonesArr[1].rect.extent.width, g_zonesArr[1].rect.extent.height,
             g_stripRect.offset.x, g_stripRect.offset.y, g_stripRect.extent.width, g_stripRect.extent.height,
             viewCount, g_wishMode, WishModeName(g_wishMode), ZonesValidateEnabled() ? 1 : 0);
}

// Lazily create the one mask handle used by wish mode 1 (Tier-2 rects).
static bool EnsureWishMask(AppXrSession &app)
{
    if (app.local3DZoneMask != XR_NULL_HANDLE) return true;
    if (app.pfnCreateLocal3DZoneMaskEXT == nullptr) return false;
    XrLocal3DZoneMaskCreateInfoDXR mci = {(XrStructureType)XR_TYPE_LOCAL_3D_ZONE_MASK_CREATE_INFO_DXR};
    mci.maskWidth = 0; // runtime picks the window backing size
    mci.maskHeight = 0;
    XrResult r = app.pfnCreateLocal3DZoneMaskEXT(app.session, &mci, &app.local3DZoneMask);
    if (XR_FAILED(r)) {
        LOG_ERROR("[zones] xrCreateLocal3DZoneMaskDXR failed (0x%x)", (unsigned)r);
        app.local3DZoneMask = XR_NULL_HANDLE;
        return false;
    }
    LOG_INFO("[zones] wish mask created (window backing size)");
    return true;
}

// Re-author the wish for the current mode (entering mode 1, or after an O
// rect toggle while in mode 1). Mode 0 authors nothing (AUTO).
static void ApplyWishAuthoring(AppXrSession &app)
{
    if (g_wishMode == 1) {
        if (!EnsureWishMask(app)) return;
        XrRect2Di rects[kNumZones];
        for (uint32_t zi = 0; zi < kNumZones; zi++) rects[zi] = g_zonesArr[zi].rect;
        XrResult r = app.pfnSetLocal3DZoneFromRectsEXT(app.local3DZoneMask, kNumZones, rects);
        if (XR_FAILED(r)) {
            LOG_ERROR("[zones] xrSetLocal3DZoneFromRectsDXR failed (0x%x)", (unsigned)r);
        }
    }
}

static const char* WishModeName(int mode)
{
    switch (mode) {
    case 1: return "explicit Tier-2 rects";
    default: return "AUTO";
    }
}

// Edge-triggered M (wish mode cycle) + O (zone B overlap toggle), set by the
// macOS event pump.
static void HandleZoneKeys(AppXrSession &app)
{
    if (g_wishModeCycleRequested) {
        g_wishModeCycleRequested = false;
        // Tier-3 (freeform render-target wish) has no Metal binding struct —
        // cycle 0 AUTO <-> 1 explicit Tier-2 rects only.
        g_wishMode = (g_wishMode + 1) % 2;
        LOG_INFO("[zones] wish mode %d (%s)", g_wishMode, WishModeName(g_wishMode));
        ApplyWishAuthoring(app);
    }

    if (g_featherCycleRequested) {
        g_featherCycleRequested = false;
        g_featherPx = g_featherPx == 0.0f ? 16.0f : (g_featherPx == 16.0f ? 32.0f : 0.0f);
        LOG_INFO("[zones] feather radius -> %.0f px on zone A (%s; zone B stays hard)", g_featherPx,
                 g_featherPx > 0.0f ? "XrDisplayZoneFeatherDXR chained" : "off — hard edge");
    }

    if (g_overlapToggleRequested) {
        g_overlapToggleRequested = false;
        g_zoneBOverlap = !g_zoneBOverlap;
        g_zonesArr[1].rect = g_zoneBOverlap ? g_zoneBOverlapRect : g_zoneBRect;
        LOG_INFO("[zones] zone B rect -> %d,%d %dx%d (%s zone A)",
                 g_zonesArr[1].rect.offset.x, g_zonesArr[1].rect.offset.y,
                 g_zonesArr[1].rect.extent.width, g_zonesArr[1].rect.extent.height,
                 g_zoneBOverlap ? "OVERLAPPING" : "beside");
        // Keep an explicit wish in sync with the moved rect.
        ApplyWishAuthoring(app);
    }
}

// Per-zone depth: zone sizes differ between zones, so the renderer's shared
// depth texture would be recreated every frame if reused here.
static void EnsureZoneDepth(MetalRenderer &r, DisplayZone &z, uint32_t w, uint32_t h)
{
    if (z.depthTex != nil && z.depthTex.width == w && z.depthTex.height == h)
        return;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                                                    width:w
                                                                                   height:h
                                                                                mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    desc.storageMode = MTLStorageModePrivate;
    z.depthTex = [r.device newTextureWithDescriptor:desc];
}

// Render one zone's swapchain image: per-zone clear (premultiplied RGBA),
// cube + grid per view tile with the zone's spin phase, then the
// content-alpha edge fade (ADR-027 rule 4) per tile — the zone blends softly
// into whatever is behind it, desktop OR another zone (the union wish mask
// cannot express per-zone fades inside an overlap).
static void RenderZoneScene(MetalRenderer &r, id<MTLTexture> target, DisplayZone &z,
                            const EyeRenderParams *eyes, int eyeCount)
{
    EnsureZoneDepth(r, z, (uint32_t)target.width, (uint32_t)target.height);

    MTLRenderPassDescriptor *rpd = [MTLRenderPassDescriptor renderPassDescriptor];
    rpd.colorAttachments[0].texture = target;
    rpd.colorAttachments[0].loadAction = MTLLoadActionClear;
    rpd.colorAttachments[0].storeAction = MTLStoreActionStore;
    rpd.colorAttachments[0].clearColor = MTLClearColorMake(
        z.clearColor[0], z.clearColor[1], z.clearColor[2], z.clearColor[3]);
    rpd.depthAttachment.texture = z.depthTex;
    rpd.depthAttachment.loadAction = MTLLoadActionClear;
    rpd.depthAttachment.storeAction = MTLStoreActionDontCare;
    rpd.depthAttachment.clearDepth = 1.0;

    id<MTLCommandBuffer> cmdBuf = [r.commandQueue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cmdBuf renderCommandEncoderWithDescriptor:rpd];

    [enc setDepthStencilState:r.depthState];

    const float zoneRotation = r.cubeRotation + z.spinPhase;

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
            const float cubeSize = 0.06f;
            const float cubeHeight = cubeSize / 2.0f;
            float model[16], rotation[16], translation[16], scale[16], tmp[16];
            mat4_scaling(scale, cubeSize);
            mat4_rotation_y(rotation, zoneRotation);
            mat4_translation(translation, 0.0f, cubeHeight, 0.0f);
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
    }

    // --- Content-alpha edge fade per view tile (after the scene) ---
    // Skipped in wish mode 1 (explicit Tier-2 rects): that wish is M=1 out
    // to the exact rect edge, and weave output carries no alpha — content
    // faded inside a hard-M=1 band weaves to opaque black (dark halo), not
    // to the desktop. Tier-2 content must fill its rect to the hard edge.
    // Also skipped while the runtime feather is active (F key, #803) so the
    // on-screen ramp on zone A is purely the runtime's — and zone B goes
    // hard as the control.
    if (g_wishMode != 1 && g_featherPx <= 0.0f) {
        FadeUniforms fu = {};
        fu.tile_px[0] = (float)z.tileW;
        fu.tile_px[1] = (float)z.tileH;
        fu.feather_px = kZoneEdgeFadePx;

        [enc setDepthStencilState:r.depthOffState];
        [enc setRenderPipelineState:r.fadePipeline];
        [enc setFragmentBytes:&fu length:sizeof(fu) atIndex:0];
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
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
    }

    [enc endEncoding];

    [cmdBuf commit];
    [cmdBuf waitUntilCompleted];
}

// Per-frame zones path: zone-scoped locate, per-zone render, submit
// [projA, projB, strip] with the zone structs chained on the projections.
static void RenderZonesFrame(AppXrSession &app, MetalRenderer &renderer, const XrFrameState &frameState)
{
    // Per-zone locate + submit data. The zone structs are chained at BOTH
    // points (locate and xrEndFrame) — same instances within the frame.
    XrDisplayZoneDXR zoneStructs[kNumZones];
    XrDisplayRigDXR rigStructs[kNumZones];
    XrDisplayZoneFeatherDXR featherStructs[kNumZones];
    std::vector<XrCompositionLayerProjectionView> projViews[kNumZones];
    uint32_t submitViewCounts[kNumZones] = {};

    for (uint32_t zi = 0; zi < kNumZones; zi++) {
        DisplayZone &z = g_zonesArr[zi];

        rigStructs[zi] = {XR_TYPE_DISPLAY_RIG_DXR};
        rigStructs[zi].pose = {{0, 0, 0, 1}, {0, 0, 0}};
        rigStructs[zi].virtualDisplayHeight = kZoneVirtualDisplayHeight;
        rigStructs[zi].ipdFactor = z.ipdFactor * g_modeRamp;
        rigStructs[zi].parallaxFactor = 1.0f;
        rigStructs[zi].perspectiveFactor = z.perspectiveFactor;

        zoneStructs[zi] = {XR_TYPE_DISPLAY_ZONE_DXR};
        zoneStructs[zi].next = &rigStructs[zi];
        zoneStructs[zi].zoneId = z.zoneId;
        zoneStructs[zi].rect = z.rect;

        // #803 opt-in feather on zone A only (zone B = hard-edged control).
        // Read at the SUBMIT chain point; harmless on the shared locate chain.
        if (zi == 0 && g_featherPx > 0.0f) {
            featherStructs[zi] = {(XrStructureType)XR_TYPE_DISPLAY_ZONE_FEATHER_DXR};
            featherStructs[zi].next = &rigStructs[zi];
            featherStructs[zi].radiusPx = g_featherPx;
            zoneStructs[zi].next = &featherStructs[zi];
        }

        XrViewLocateInfo locateInfo = {XR_TYPE_VIEW_LOCATE_INFO};
        locateInfo.next = &zoneStructs[zi];
        locateInfo.viewConfigurationType = app.viewConfigType;
        locateInfo.displayTime = frameState.predictedDisplayTime;
        locateInfo.space = app.localSpace;

        XrViewState viewState = {XR_TYPE_VIEW_STATE};
        uint32_t viewCountOutput = 0;
        XrView zoneViews[8];
        for (uint32_t vi = 0; vi < 8; vi++) zoneViews[vi] = {XR_TYPE_VIEW};
        XrResult lr = xrLocateViews(app.session, &locateInfo, &viewState, 8, &viewCountOutput, zoneViews);
        if (XR_FAILED(lr) || viewCountOutput == 0) {
            static bool warned = false;
            if (!warned) {
                warned = true;
                LOG_WARN("[zones] zone %u zone-scoped xrLocateViews failed (0x%x)", z.zoneId, (unsigned)lr);
            }
            submitViewCounts[zi] = 0;
            continue;
        }

        const uint32_t n = viewCountOutput < z.tileCount ? viewCountOutput : z.tileCount;
        // ADR-041: a zone layer is an XrCompositionLayerProjection too, so it
        // goes through the same gate — render n tiles, submit every located
        // view, alias the inactive tail after the fill loop below.
        submitViewCounts[zi] = viewCountOutput;
        projViews[zi].assign(viewCountOutput, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});

        // Render-ready views -> matrices. ZDP-anchored clip: near = ez - vH,
        // far = ez + 1000*vH, ez = rig-local eye distance to the zone's
        // virtual display plane (identity rig here, so ez = pose z).
        // mat4_from_xr_fov is Metal [0,1]-native — no remap.
        std::vector<EyeRenderParams> eyes(n);
        for (uint32_t vi = 0; vi < n; vi++) {
            const XrView &v = zoneViews[vi];
            mat4_view_from_xr_pose(eyes[vi].viewMat, v.pose);
            const float ez = RigLocalEyeZ(rigStructs[zi].pose, v.pose.position);
            const float vH = kZoneVirtualDisplayHeight;
            const float nearZ = (ez - vH > 0.001f) ? (ez - vH) : 0.001f;
            const float farZ = ez + 1000.0f * vH;
            mat4_from_xr_fov(eyes[vi].projMat, v.fov, nearZ, farZ);
            eyes[vi].viewportX = vi * z.tileW;
            eyes[vi].viewportY = 0;
            eyes[vi].width = z.tileW;
            eyes[vi].height = z.tileH;

            projViews[zi][vi].subImage.swapchain = z.swapchain;
            projViews[zi][vi].subImage.imageRect.offset = {(int32_t)(vi * z.tileW), 0};
            projViews[zi][vi].subImage.imageRect.extent = {(int32_t)z.tileW, (int32_t)z.tileH};
            projViews[zi][vi].subImage.imageArrayIndex = 0;
            projViews[zi][vi].pose = v.pose;
            projViews[zi][vi].fov = v.fov;
        }

        // ADR-041: the inactive tail keeps its own located pose/fov and aliases
        // tile 0's subimage — zone-sized, which is what this layer wants.
        DxrAliasInactiveViews(projViews[zi].data(), zoneViews, viewCountOutput, n);

        // Acquire this zone's swapchain image and render every view tile.
        XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        uint32_t imageIndex = 0;
        if (XR_FAILED(xrAcquireSwapchainImage(z.swapchain, &ai, &imageIndex))) {
            submitViewCounts[zi] = 0;
            continue;
        }
        XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
        wi.timeout = XR_INFINITE_DURATION;
        xrWaitSwapchainImage(z.swapchain, &wi);

        RenderZoneScene(renderer, z.images[imageIndex], z, eyes.data(), (int)n);

        XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xrReleaseSwapchainImage(z.swapchain, &ri);
    }

    // Layer list: [projA (zone A chained), projB (zone B chained), strip].
    XrCompositionLayerProjection projLayers[kNumZones];
    XrCompositionLayerLocal2DDXR stripLayer = {(XrStructureType)XR_TYPE_COMPOSITION_LAYER_LOCAL_2D_DXR};
    const XrCompositionLayerBaseHeader *layers[kNumZones + 1] = {};
    uint32_t layerCount = 0;

    for (uint32_t zi = 0; zi < kNumZones; zi++) {
        if (submitViewCounts[zi] == 0) continue;
        projLayers[zi] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        projLayers[zi].next = &zoneStructs[zi]; // SAME instance as the locate chain
        // Content alpha is meaningful (zone B translucent bg + the edge
        // fade): declare source-alpha blending (premultiplied bytes).
        projLayers[zi].layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
        projLayers[zi].space = app.localSpace;
        projLayers[zi].viewCount = submitViewCounts[zi];
        projLayers[zi].views = projViews[zi].data();
        layers[layerCount++] = (const XrCompositionLayerBaseHeader *)&projLayers[zi];
    }

    if (g_strip.swapchain != XR_NULL_HANDLE) {
        stripLayer.layerFlags = 0; // opaque content
        stripLayer.subImage.swapchain = g_strip.swapchain;
        stripLayer.subImage.imageRect.offset = {0, 0};
        stripLayer.subImage.imageRect.extent = {(int32_t)g_strip.w, (int32_t)g_strip.h};
        stripLayer.subImage.imageArrayIndex = 0;
        stripLayer.rect = g_stripRect;
        layers[layerCount++] = (const XrCompositionLayerBaseHeader *)&stripLayer;
    }

    // Zones alpha-composite against the DESKTOP by design (translucent zone
    // backgrounds, content-alpha edge fades, transparent unzoned regions) —
    // submit ALPHA_BLEND whenever the runtime advertises it. With OPAQUE the
    // whole window floor is black and every translucent pixel reads as
    // "faded to black".
    static XrEnvironmentBlendMode zonesBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    static bool blendModeResolved = false;
    if (!blendModeResolved) {
        blendModeResolved = true;
        XrEnvironmentBlendMode modes[8];
        uint32_t count = 0;
        if (XR_SUCCEEDED(xrEnumerateEnvironmentBlendModes(app.instance, app.systemId,
                                                          app.viewConfigType, 8, &count, modes))) {
            for (uint32_t i = 0; i < count; i++) {
                if (modes[i] == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) {
                    zonesBlendMode = XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND;
                    break;
                }
            }
        }
        if (zonesBlendMode == XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND) {
            LOG_INFO("[zones] runtime advertises ALPHA_BLEND — compositing zones over the desktop");
        } else {
            LOG_WARN("[zones] ALPHA_BLEND not advertised — zones composite over an opaque black window");
        }
    }

    XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
    endInfo.displayTime = frameState.predictedDisplayTime;
    endInfo.environmentBlendMode = zonesBlendMode;
    endInfo.layerCount = layerCount;
    endInfo.layers = layers;

    // Per-frame wish reference: absent in AUTO (mode 0) unless validation is
    // requested; in mode 1 the mask is the frame's wish, atomic with the
    // layer set.
    XrDisplayZonesFrameEndInfoDXR zonesEnd = {(XrStructureType)XR_TYPE_DISPLAY_ZONES_FRAME_END_INFO_DXR};
    zonesEnd.flags = 0;
    zonesEnd.wishMask = XR_NULL_HANDLE;
    bool chainZonesEnd = false;
    if (g_wishMode >= 1 && app.local3DZoneMask != XR_NULL_HANDLE) {
        zonesEnd.wishMask = app.local3DZoneMask;
        chainZonesEnd = true;
    }
    if (ZonesValidateEnabled()) {
        zonesEnd.flags |= XR_DISPLAY_ZONES_FRAME_END_VALIDATE_BIT_DXR;
        chainZonesEnd = true;
    }
    if (chainZonesEnd) {
        endInfo.next = &zonesEnd;
    }

    xrEndFrame(app.session, &endInfo);
}

// ============================================================================
// Event handling
// ============================================================================

static void PollEvents(AppXrSession &app)
{
    XrEventDataBuffer event = {XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(app.instance, &event) == XR_SUCCESS) {
        switch (event.type) {
        case (XrStructureType)XR_TYPE_EVENT_DATA_DISPLAY_ZONE_METRICS_CHANGED_DXR: {
            // ADR-027 advisory: per-zone recommended view sizes may have
            // changed. Stale sizes stay correct, just soft (the runtime
            // scaled-blits view tiles to rects) — log-only here.
            LOG_INFO("[zones] display-zone metrics changed (advisory) — zone view sizes may be stale");
            break;
        }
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
    (void)argc; (void)argv;
    signal(SIGINT, SignalHandler);
    signal(SIGTERM, SignalHandler);

    LOG_INFO("=== Metal Cube Zones TEXTURE OpenXR (XR_DXR_display_zones parity test, ADR-027) ===");

    // Autonomous-verification dump (DXR_TEXDUMP): reads the shared IOSurface
    // back to a PNG at the warmup frame gate. "1" or empty-but-present →
    // default path; any other value is the literal path.
    {
        const char *e = getenv("DXR_TEXDUMP");
        if (e != NULL) {
            g_texDumpEnabled = true;
            if (e[0] == '\0' || (e[0] == '1' && e[1] == '\0')) {
                g_texDumpPath = "/tmp/zones_texture_readback.png";
            } else {
                g_texDumpPath = e;
            }
            LOG_INFO("DXR_TEXDUMP set — IOSurface readback will dump to %s at frame %ld",
                     g_texDumpPath.c_str(), kTexDumpFrame);
        }
    }

    // Headless validation knobs: preselect the M / O key states.
    {
        const char *e = getenv("DXR_ZONES_WISH_MODE");
        if (e != NULL && *e == '1') {
            g_wishMode = 1;
            LOG_INFO("DXR_ZONES_WISH_MODE=1 — starting in explicit Tier-2 rects wish mode");
        }
        e = getenv("DXR_ZONES_OVERLAP");
        if (e != NULL && *e == '1') {
            g_zoneBOverlap = true;
            LOG_INFO("DXR_ZONES_OVERLAP=1 — zone B starts on the overlap rect");
        }
        e = getenv("DXR_ZONES_FEATHER");
        if (e != NULL && atof(e) > 0.0) {
            g_featherPx = (float)atof(e);
            LOG_INFO("DXR_ZONES_FEATHER=%.0f — zone A starts with the runtime feather chained", g_featherPx);
        }
    }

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

    // TEXTURE MODE: create the shared IOSurface BEFORE the session (the cocoa
    // binding chains it at xrCreateSession). Size it to the worst-case atlas
    // across all rendering modes — same computation as CreateSwapchain and as
    // cube_texture_metal_macos. For the zones path the runtime composites the
    // full-window multi-zone super-atlas into this surface.
    {
        uint32_t ioW = 0, ioH = 0;
        if (app.renderingModeCount > 0 && app.displayPixelWidth > 0 && app.displayPixelHeight > 0) {
            for (uint32_t i = 0; i < app.renderingModeCount; i++) {
                uint32_t mw = (uint32_t)(app.renderingModeTileColumns[i] * app.renderingModeScaleX[i] * app.displayPixelWidth);
                uint32_t mh = (uint32_t)(app.renderingModeTileRows[i] * app.renderingModeScaleY[i] * app.displayPixelHeight);
                if (mw > ioW) ioW = mw;
                if (mh > ioH) ioH = mh;
            }
        }
        if (ioW == 0 || ioH == 0) {
            // Fallback: display dims, else stereo-SBS of the recommended view.
            ioW = app.displayPixelWidth > 0 ? app.displayPixelWidth
                                            : app.configViews[0].recommendedImageRectWidth * 2;
            ioH = app.displayPixelHeight > 0 ? app.displayPixelHeight
                                             : app.configViews[0].recommendedImageRectHeight;
        }
        LOG_INFO("IOSurface dimensions (worst-case atlas): %ux%u", ioW, ioH);
        if (!CreateIOSurface(ioW, ioH, renderer.device)) {
            LOG_ERROR("Failed to create shared IOSurface");
            return 1;
        }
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
    LOG_INFO("Zones:    M=wish mode (AUTO/Tier-2 rects), O=zone B overlap toggle, "
             "F=zone A feather 0/16/32px, DXR_ZONES_VALIDATE=1, DXR_ZONES_FEATHER=<px>");

    auto lastTime = std::chrono::high_resolution_clock::now();

    while (g_running && !app.exitRequested) {
        auto now = std::chrono::high_resolution_clock::now();
        float dt = std::chrono::duration<float>(now - lastTime).count();
        lastTime = now;

        PumpMacOSEvents();
        PollEvents(app);

        // Rendering mode requests (V=cycle next, 0-8=jump absolute) go through
        // displayxr-common's dxr::ModeSwitch::step() (README "Smooth 2D<->3D
        // transitions"). Zones carry their own ipdFactor (zone A 1.0, zone B
        // 0.6) on top of the user-tuned main rig, so the sequencer runs as a
        // normalised SCALE (steadyIpd = 1): g_modeRamp multiplies every rig's
        // ipdFactor below. The runtime owns the current mode; the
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
                app.currentModeIndex, 1.0f);
            g_modeRamp = f.ipd;
            if (f.fire && canRequest)
                app.pfnRequestDisplayRenderingModeEXT(app.session, f.mode);
            if (g_modeSwitchKnob.tracing() && (wasActive || g_modeSwitch.active()))
                LOG_INFO("ModeSwitch trace: dt=%.4f ramp=%.4f fire=%d mode=%u current=%u", dt, f.ipd,
                         (int)f.fire, f.mode, app.currentModeIndex);
        }

        UpdateCameraMovement(g_input, dt, app.displayHeightM);

        if (!app.sessionRunning) {
            usleep(10000);
            continue;
        }

        // Update animation
        renderer.cubeRotation += dt * g_spinSpeed; // agent-settable via cube-metal__set_spin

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

        // ---- zones path (XR_DXR_display_zones, ADR-027) --------------------
        if (g_hasDisplayZonesExt && !g_zonesActive && !g_zonesAttempted &&
            g_frameCounter >= kZonesActivationFrame) {
            TryActivateZones(app);
        }
        if (g_zonesActive && g_hasDisplayZonesExt) {
            HandleZoneKeys(app);
            if (frameState.shouldRender) {
                RenderZonesFrame(app, renderer, frameState);
            } else {
                XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
                endInfo.displayTime = frameState.predictedDisplayTime;
                endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                endInfo.layerCount = 0;
                endInfo.layers = nullptr;
                xrEndFrame(app.session, &endInfo);
            }
            // TEXTURE MODE: the runtime composited the full-window multi-zone
            // super-atlas into our shared IOSurface — present it ourselves and
            // run the readback verification.
            PresentAndMaybeDump(renderer);
            g_frameCounter++;
            g_avgFrameTime = g_avgFrameTime * 0.95 + dt * 0.05;
            continue;
        }

        // ---- fallback: plain single-projection cube (extension missing,
        // zones activation failed, or pre-activation frames) ------------------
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
                cameraRig.ipdFactor = g_input.viewParams.ipdFactor * g_modeRamp;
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
                displayRig.ipdFactor = g_input.viewParams.ipdFactor * g_modeRamp;
                displayRig.parallaxFactor = g_input.viewParams.parallaxFactor;
                displayRig.perspectiveFactor = g_input.viewParams.perspectiveFactor;
                locateInfo.next = &displayRig;
            }
            viewState.next = &viewRigRaw;
        }

        uint32_t viewCount = 0;
        xrLocateViews(app.session, &locateInfo, &viewState, (uint32_t)views.size(), &viewCount, views.data());

        // Capture the runtime's resolved CANVAS size (the window client area in
        // meters) — the physical_height_m the Kooima/rig math runs on, which the
        // C-toggle converter must match (windowed → smaller than the display).
        if (useRig && viewRigRaw.canvasSizeMeters.height > 0.0f) {
            g_input.canvasWidthM = viewRigRaw.canvasSizeMeters.width;
            g_input.canvasHeightM = viewRigRaw.canvasSizeMeters.height;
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

        // Dynamic arrays for N-view rendering
        std::vector<XrCompositionLayerProjectionView> projViews(locatedCount, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});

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
                renderW = g_windowW;
                renderH = g_windowH;
                if (renderW > app.swapchain.width) renderW = app.swapchain.width;
                if (renderH > app.swapchain.height) renderH = app.swapchain.height;
            } else {
                renderW = (uint32_t)(g_windowW * scaleX);
                renderH = (uint32_t)(g_windowH * scaleY);
                if (renderW > maxTileW) renderW = maxTileW;
                if (renderH > maxTileH) renderH = maxTileH;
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

            rendered = true;
            std::vector<EyeRenderParams> eyeParams(eyeCount);
            for (int eye = 0; eye < eyeCount; eye++) {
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
                uint32_t vpX = tileX * renderW;
                uint32_t vpY = tileY * renderH;
                eyeParams[eye].viewportX = vpX;
                eyeParams[eye].viewportY = vpY;
                eyeParams[eye].width = renderW;
                eyeParams[eye].height = renderH;

                projViews[eye].subImage.swapchain = app.swapchain.swapchain;
                projViews[eye].subImage.imageRect.offset = {(int32_t)vpX, (int32_t)vpY};
                projViews[eye].subImage.imageRect.extent = {
                    (int32_t)renderW, (int32_t)renderH};
                projViews[eye].subImage.imageArrayIndex = 0;
                projViews[eye].pose = views[eye < (int)viewCount ? eye : 0].pose;
                projViews[eye].fov = submitFov;
            }

            // ADR-041: fill the inactive tail [eyeCount, locatedCount). Each
            // keeps its OWN located pose/fov; only the subimage is aliased onto
            // view 0's, and the runtime discards those pixels.
            DxrAliasInactiveViews(projViews.data(), views.data(), locatedCount, (uint32_t)eyeCount);

            RenderScene(renderer, app.swapchain.images[imageIndex], eyeParams.data(), eyeCount);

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
                            "cube_zones_texture_metal_macos", tileColumns, tileRows);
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
            const XrCompositionLayerBaseHeader *layers[3] = {
                (XrCompositionLayerBaseHeader *)&projLayer, nullptr, nullptr};
            uint32_t layerCount = (rendered && frameState.shouldRender) ? 1 : 0;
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

            xrEndFrame(app.session, &endInfo);
        }

        // TEXTURE MODE: present the IOSurface ourselves (fallback /
        // pre-activation path — projection-only composite) + verification.
        PresentAndMaybeDump(renderer);

        g_frameCounter++;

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
    for (uint32_t zi = 0; zi < kNumZones; zi++) {
        if (g_zonesArr[zi].swapchain != XR_NULL_HANDLE) {
            xrDestroySwapchain(g_zonesArr[zi].swapchain);
        }
    }
    if (g_strip.swapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(g_strip.swapchain);
    }
    if (g_panel1.swapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(g_panel1.swapchain);
    }
    if (g_panel2.swapchain != XR_NULL_HANDLE) {
        xrDestroySwapchain(g_panel2.swapchain);
    }
    if (app.swapchain.swapchain)
        xrDestroySwapchain(app.swapchain.swapchain);
    if (app.localSpace)
        xrDestroySpace(app.localSpace);
    if (app.viewSpace)
        xrDestroySpace(app.viewSpace);
    if (app.session)
        xrDestroySession(app.session);
    if (app.instance)
        xrDestroyInstance(app.instance);

    // Texture-mode shared IOSurface.
    g_ioSurfaceReadTexture = nil;
    if (g_ioSurface != NULL) {
        CFRelease(g_ioSurface);
        g_ioSurface = NULL;
    }

    LOG_INFO("Clean shutdown complete");
    return 0;
}
