// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  OpenGL OpenXR spinning cube with external window (macos_gl_binding)
 *
 * Demonstrates XR_DXR_macos_gl_binding with OpenGL: the app creates its own
 * NSWindow + NSOpenGLView and passes the CGL context to the runtime.
 * The runtime routes GL rendering through the Metal native compositor
 * using IOSurface-backed GL_TEXTURE_RECTANGLE textures.
 *
 * Features:
 * - App creates and owns the NSWindow (XR_DXR_cocoa_window_binding)
 * - Mouse drag camera rotation, scroll zoom, WASD movement
 * - OpenGL rendering (macOS legacy GL 4.1, no Metal/Vulkan)
 * - ESC to quit, Space to reset view
 */

#import <Cocoa/Cocoa.h>
#import <OpenGL/OpenGL.h>
#import <OpenGL/gl3.h>

#define XR_USE_GRAPHICS_API_OPENGL
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <openxr/XR_DXR_cocoa_window_binding.h>
#include <openxr/XR_DXR_macos_gl_binding.h>

#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <chrono>
#include <algorithm>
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
#include <openxr/XR_DXR_atlas_capture.h>
#include <openxr/XR_DXR_view_rig.h>
#include <openxr/XR_DXR_cursor_depth.h>
#include "cursor_depth.h" // dxr::CursorDepth — XR_DXR_cursor_depth bookkeeping (ADR-046)
#include "dxr_view_config.h" // #1486 PRIMARY_MULTIVIEW_DXR opt-in
#include "dxr_worst_case.h"  // INV-4.2: size the swapchain once at the stated worst case
#include "dxr_stylus.h"      // --stylus: the shared OpenXR half (ADR-034 Amendment 8)

// ============================================================================
// Logging
// ============================================================================

#define LOG_INFO(fmt, ...) fprintf(stderr, "[INFO] " fmt "\n", ##__VA_ARGS__)
#define LOG_WARN(fmt, ...) fprintf(stderr, "[WARN] " fmt "\n", ##__VA_ARGS__)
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
// grid program. A rising edge of the front cluster click buzzes that hand.
// Drive it with the sim-stylus provider (DXR_INPUT_SIM_STYLUS_ENABLE=1) or any
// stylus input provider.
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

#define XR_CHECK(call)                                                         \
    do {                                                                       \
        XrResult _r = (call);                                                  \
        if (XR_FAILED(_r)) {                                                   \
            LOG_ERROR("OpenXR error %d at %s:%d", _r, __FILE__, __LINE__);     \
            return false;                                                      \
        }                                                                      \
    } while (0)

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
    // OpenGL uses z range [-1, 1]
    m[10] = -(farZ + nearZ) / (farZ - nearZ);
    m[11] = -1.0f;
    m[14] = -(2.0f * farZ * nearZ) / (farZ - nearZ);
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
// Quaternion helpers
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
// GLSL shaders (OpenGL 4.1 core profile)
// ============================================================================

// Cube vertex shader — uses GL_TEXTURE_RECTANGLE (unnormalized coords)
static const char *g_cubeVertexShader = R"GLSL(
#version 410 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec4 aColor;
layout(location = 2) in vec2 aUV;
layout(location = 3) in vec3 aNormal;
layout(location = 4) in vec3 aTangent;

uniform mat4 uMVP;
uniform mat4 uModel;
uniform vec2 uTexSize; // pixel dimensions for TEXTURE_RECTANGLE

out vec2 vUV;
out vec3 vWorldNormal;
out vec3 vWorldTangent;

void main() {
    gl_Position = uMVP * vec4(aPos, 1.0);
    vUV = aUV * uTexSize;  // scale [0,1] to pixel coords for TEXTURE_RECTANGLE
    vWorldNormal = (uModel * vec4(aNormal, 0.0)).xyz;
    vWorldTangent = (uModel * vec4(aTangent, 0.0)).xyz;
}
)GLSL";

static const char *g_cubeFragmentShader = R"GLSL(
#version 410 core
uniform sampler2DRect uBasecolorTex;
uniform sampler2DRect uNormalTex;
uniform sampler2DRect uAOTex;

in vec2 vUV;
in vec3 vWorldNormal;
in vec3 vWorldTangent;

out vec4 fragColor;

void main() {
    vec4 baseColor = texture(uBasecolorTex, vUV);
    vec3 normalMap = texture(uNormalTex, vUV).xyz * 2.0 - 1.0;
    float ao = texture(uAOTex, vUV).r;

    vec3 N = normalize(vWorldNormal);
    vec3 T = normalize(vWorldTangent);
    vec3 B = cross(N, T);
    mat3 TBN = mat3(T, B, N);
    vec3 normal = normalize(TBN * normalMap);

    vec3 lightDir = normalize(vec3(0.3, 0.5, 1.0));
    float diffuse = max(dot(normal, lightDir), 0.0) * 0.8 * ao;
    float ambient = 0.3 + 0.15 * ao;

    fragColor = vec4(baseColor.rgb * (diffuse + ambient), 1.0);
}
)GLSL";

// Grid shaders
static const char *g_gridVertexShader = R"GLSL(
#version 410 core
layout(location = 0) in vec3 aPos;
uniform mat4 uMVP;
void main() {
    gl_Position = uMVP * vec4(aPos, 1.0);
}
)GLSL";

static const char *g_gridFragmentShader = R"GLSL(
#version 410 core
uniform vec4 uColor;
out vec4 fragColor;
void main() {
    fragColor = uColor;
}
)GLSL";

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
// GL shader compilation helpers
// ============================================================================

static GLuint CompileShader(GLenum type, const char *source)
{
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        LOG_ERROR("Shader compile error: %s", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

static GLuint LinkProgram(GLuint vs, GLuint fs)
{
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    GLint ok = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024];
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        LOG_ERROR("Program link error: %s", log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

// ============================================================================
// OpenGL renderer
// ============================================================================

struct GLRenderer {
    // Shader programs
    GLuint cubeProgram;
    GLuint gridProgram;

    // Cube uniforms
    GLint cubeLocMVP, cubeLocModel, cubeLocTexSize;
    GLint cubeLocBasecolor, cubeLocNormal, cubeLocAO;

    // Grid uniforms
    GLint gridLocMVP, gridLocColor;

    // Geometry
    GLuint cubeVAO, cubeVBO, cubeEBO;
    GLuint gridVAO, gridVBO;
    int gridVertexCount;
    // XR_DXR_cursor_depth app-drawn sprite (DISPLAYXR_CURSOR_DEPTH_DRAW=app):
    // crosshair lines, drawn with the grid program.
    GLuint cursorVAO = 0, cursorVBO = 0;
    int cursorVertexCount = 0;

    // Textures (GL_TEXTURE_RECTANGLE for loaded images)
    GLuint textures[3]; // basecolor, normal, AO
    int texSizes[3][2]; // width, height per texture

    // Depth buffer (renderbuffer)
    GLuint depthRBO;
    GLuint fbo;
    uint32_t depthWidth, depthHeight;

    float cubeRotation;
};

// ============================================================================
// Texture loading (into GL_TEXTURE_RECTANGLE)
// ============================================================================

static GLuint LoadTextureRect(const char *path, int *outW, int *outH,
                               uint8_t fallbackR, uint8_t fallbackG, uint8_t fallbackB)
{
    GLuint tex;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_RECTANGLE, tex);

    int w, h, channels;
    stbi_uc *pixels = stbi_load(path, &w, &h, &channels, 4);

    if (!pixels) {
        LOG_WARN("Texture not found: %s (using fallback)", path);
        w = h = 1;
        uint8_t fallback[4] = {fallbackR, fallbackG, fallbackB, 255};
        glTexImage2D(GL_TEXTURE_RECTANGLE, 0, GL_RGBA8, 1, 1, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, fallback);
    } else {
        glTexImage2D(GL_TEXTURE_RECTANGLE, 0, GL_RGBA8, w, h, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        stbi_image_free(pixels);
        LOG_INFO("Loaded texture: %s (%dx%d)", path, w, h);
    }

    glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_RECTANGLE, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glBindTexture(GL_TEXTURE_RECTANGLE, 0);

    *outW = w;
    *outH = h;
    return tex;
}

// ============================================================================
// Renderer setup
// ============================================================================

static bool InitRenderer(GLRenderer &r)
{
    LOG_INFO("OpenGL context:");
    LOG_INFO("  GL_VERSION: %s", glGetString(GL_VERSION));
    LOG_INFO("  GL_RENDERER: %s", glGetString(GL_RENDERER));
    LOG_INFO("  GL_VENDOR: %s", glGetString(GL_VENDOR));

    // Compile cube shaders
    GLuint cubeVS = CompileShader(GL_VERTEX_SHADER, g_cubeVertexShader);
    GLuint cubeFS = CompileShader(GL_FRAGMENT_SHADER, g_cubeFragmentShader);
    if (!cubeVS || !cubeFS) return false;
    r.cubeProgram = LinkProgram(cubeVS, cubeFS);
    glDeleteShader(cubeVS);
    glDeleteShader(cubeFS);
    if (!r.cubeProgram) return false;

    r.cubeLocMVP = glGetUniformLocation(r.cubeProgram, "uMVP");
    r.cubeLocModel = glGetUniformLocation(r.cubeProgram, "uModel");
    r.cubeLocTexSize = glGetUniformLocation(r.cubeProgram, "uTexSize");
    r.cubeLocBasecolor = glGetUniformLocation(r.cubeProgram, "uBasecolorTex");
    r.cubeLocNormal = glGetUniformLocation(r.cubeProgram, "uNormalTex");
    r.cubeLocAO = glGetUniformLocation(r.cubeProgram, "uAOTex");

    // Compile grid shaders
    GLuint gridVS = CompileShader(GL_VERTEX_SHADER, g_gridVertexShader);
    GLuint gridFS = CompileShader(GL_FRAGMENT_SHADER, g_gridFragmentShader);
    if (!gridVS || !gridFS) return false;
    r.gridProgram = LinkProgram(gridVS, gridFS);
    glDeleteShader(gridVS);
    glDeleteShader(gridFS);
    if (!r.gridProgram) return false;

    r.gridLocMVP = glGetUniformLocation(r.gridProgram, "uMVP");
    r.gridLocColor = glGetUniformLocation(r.gridProgram, "uColor");

    // Cube VAO
    glGenVertexArrays(1, &r.cubeVAO);
    glBindVertexArray(r.cubeVAO);

    glGenBuffers(1, &r.cubeVBO);
    glBindBuffer(GL_ARRAY_BUFFER, r.cubeVBO);
    glBufferData(GL_ARRAY_BUFFER, sizeof(g_cubeVertices), g_cubeVertices, GL_STATIC_DRAW);

    glGenBuffers(1, &r.cubeEBO);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, r.cubeEBO);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof(g_cubeIndices), g_cubeIndices, GL_STATIC_DRAW);

    // pos
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(CubeVertex),
                          (void *)offsetof(CubeVertex, pos));
    glEnableVertexAttribArray(0);
    // color
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, sizeof(CubeVertex),
                          (void *)offsetof(CubeVertex, color));
    glEnableVertexAttribArray(1);
    // uv
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, sizeof(CubeVertex),
                          (void *)offsetof(CubeVertex, uv));
    glEnableVertexAttribArray(2);
    // normal
    glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, sizeof(CubeVertex),
                          (void *)offsetof(CubeVertex, normal));
    glEnableVertexAttribArray(3);
    // tangent
    glVertexAttribPointer(4, 3, GL_FLOAT, GL_FALSE, sizeof(CubeVertex),
                          (void *)offsetof(CubeVertex, tangent));
    glEnableVertexAttribArray(4);

    glBindVertexArray(0);

    // Grid VAO
    auto gridVerts = BuildGridVertices();
    r.gridVertexCount = (int)gridVerts.size();

    glGenVertexArrays(1, &r.gridVAO);
    glBindVertexArray(r.gridVAO);

    glGenBuffers(1, &r.gridVBO);
    glBindBuffer(GL_ARRAY_BUFFER, r.gridVBO);
    glBufferData(GL_ARRAY_BUFFER, gridVerts.size() * sizeof(GridVertex), gridVerts.data(), GL_STATIC_DRAW);

    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(GridVertex), (void *)0);
    glEnableVertexAttribArray(0);

    glBindVertexArray(0);

    // XR_DXR_cursor_depth app-drawn sprite: crosshair + small square in its
    // XY plane, unit = the sprite height the runtime returns (same lines as
    // cube_handle_vk_macos).
    {
        static const GridVertex cursorLines[] = {
            {{-0.5f, 0.0f, 0.0f}}, {{-0.15f, 0.0f, 0.0f}}, {{0.15f, 0.0f, 0.0f}}, {{0.5f, 0.0f, 0.0f}},
            {{0.0f, -0.5f, 0.0f}}, {{0.0f, -0.15f, 0.0f}}, {{0.0f, 0.15f, 0.0f}}, {{0.0f, 0.5f, 0.0f}},
            {{-0.15f, -0.15f, 0.0f}}, {{0.15f, -0.15f, 0.0f}}, {{0.15f, -0.15f, 0.0f}}, {{0.15f, 0.15f, 0.0f}},
            {{0.15f, 0.15f, 0.0f}}, {{-0.15f, 0.15f, 0.0f}}, {{-0.15f, 0.15f, 0.0f}}, {{-0.15f, -0.15f, 0.0f}},
        };
        r.cursorVertexCount = (int)(sizeof(cursorLines) / sizeof(cursorLines[0]));
        glGenVertexArrays(1, &r.cursorVAO);
        glBindVertexArray(r.cursorVAO);
        glGenBuffers(1, &r.cursorVBO);
        glBindBuffer(GL_ARRAY_BUFFER, r.cursorVBO);
        glBufferData(GL_ARRAY_BUFFER, sizeof(cursorLines), cursorLines, GL_STATIC_DRAW);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(GridVertex), (void *)0);
        glEnableVertexAttribArray(0);
        glBindVertexArray(0);
    }

    // Load textures
    std::string texDir = GetTextureDir();
    r.textures[0] = LoadTextureRect((texDir + "Wood_Crate_001_basecolor.jpg").c_str(),
                                     &r.texSizes[0][0], &r.texSizes[0][1], 200, 200, 200);
    r.textures[1] = LoadTextureRect((texDir + "Wood_Crate_001_normal.jpg").c_str(),
                                     &r.texSizes[1][0], &r.texSizes[1][1], 128, 128, 255);
    r.textures[2] = LoadTextureRect((texDir + "Wood_Crate_001_ambientOcclusion.jpg").c_str(),
                                     &r.texSizes[2][0], &r.texSizes[2][1], 255, 255, 255);

    r.cubeRotation = 0.0f;
    r.depthRBO = 0;
    r.fbo = 0;
    r.depthWidth = r.depthHeight = 0;

    LOG_INFO("OpenGL renderer initialized");
    return true;
}

// ============================================================================
// Ensure FBO + depth renderbuffer for rendering into swapchain textures
// ============================================================================

static void EnsureFBO(GLRenderer &r, uint32_t w, uint32_t h)
{
    if (r.fbo == 0) {
        glGenFramebuffers(1, &r.fbo);
    }
    if (r.depthRBO == 0 || r.depthWidth != w || r.depthHeight != h) {
        if (r.depthRBO) glDeleteRenderbuffers(1, &r.depthRBO);
        glGenRenderbuffers(1, &r.depthRBO);
        glBindRenderbuffer(GL_RENDERBUFFER, r.depthRBO);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F, w, h);
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        r.depthWidth = w;
        r.depthHeight = h;
    }
}

// ============================================================================
// Render scene into swapchain texture (GL_TEXTURE_RECTANGLE)
// ============================================================================

// ============================================================================
// XR_DXR_cursor_depth (ADR-046) — same adoption as cube_handle_metal_macos.
//
// The app owns the depth: it answers "ray -> first cube hit" (RayHitCube) and
// displayxr-common's dxr::CursorDepth does the rest — the pointer as a canvas
// UV, the footprint rays from the outer eyes of the previous locate, the
// nearest hit, the struct chain on xrLocateViews, and hiding the OS cursor
// exactly while the depth cursor replaces it. Spec v5 (ADR-046
// Amendment 2 B), the default: the runtime DRAWS the cursor
// (XrCursorDepthDrawInfoDXR) - its default look, or our own sprite with
// DISPLAYXR_CURSOR_DEPTH_SPRITE=custom - and the app hides the OS cursor
// exactly while XrCursorDepthDrawStateDXR::willDraw.
// DISPLAYXR_CURSOR_DEPTH_DRAW=app draws a crosshair from the placement
// instead. DISPLAYXR_CURSOR_DEPTH=0 opts out; DISPLAYXR_CURSOR_DEPTH_UV=u,v
// scripts the cursor for headless capture.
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

// Model matrix of the app-drawn cursor sprite: pose (rotation then
// translation), scaled by the returned height. Column-major, like the other
// mat4_* helpers.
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
    mat4_scaling(scl, g_cursorDraw.height);
    mat4_multiply(tmp, rot, scl);
    mat4_multiply(out, trans, tmp);
}

static void RenderScene(GLRenderer &r, GLuint targetTex, uint32_t targetW, uint32_t targetH,
                         const EyeRenderParams *eyes, int eyeCount)
{
    EnsureFBO(r, targetW, targetH);

    // Bind FBO with swapchain texture as color attachment
    glBindFramebuffer(GL_FRAMEBUFFER, r.fbo);
    // Swapchain textures are GL_TEXTURE_2D when using GL native compositor,
    // GL_TEXTURE_RECTANGLE when using Metal compositor (IOSurface-backed).
    // Detect by checking if the texture is bound to TEXTURE_2D or TEXTURE_RECTANGLE.
    GLint prev_tex2d = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex2d);
    glBindTexture(GL_TEXTURE_2D, targetTex);
    GLint tex_width = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &tex_width);
    glBindTexture(GL_TEXTURE_2D, prev_tex2d);
    GLenum texTarget = (tex_width > 0) ? GL_TEXTURE_2D : GL_TEXTURE_RECTANGLE;
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, texTarget, targetTex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, r.depthRBO);

    GLenum fbStatus = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (fbStatus != GL_FRAMEBUFFER_COMPLETE) {
        LOG_ERROR("Framebuffer incomplete: 0x%x", fbStatus);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return;
    }

    glClearColor(0.05f, 0.05f, 0.08f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);

    for (int e = 0; e < eyeCount; e++) {
        const EyeRenderParams &eye = eyes[e];
        glViewport(eye.viewportX, eye.viewportY, eye.width, eye.height);
        glScissor(eye.viewportX, eye.viewportY, eye.width, eye.height);
        glEnable(GL_SCISSOR_TEST);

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

            float mvp[16];
            mat4_multiply(mvp, vp_mat, model);

            glUseProgram(r.cubeProgram);
            glUniformMatrix4fv(r.cubeLocMVP, 1, GL_FALSE, mvp);
            glUniformMatrix4fv(r.cubeLocModel, 1, GL_FALSE, model);
            // Pass basecolor texture size for TEXTURE_RECTANGLE UV scaling
            glUniform2f(r.cubeLocTexSize,
                        (float)r.texSizes[0][0], (float)r.texSizes[0][1]);

            // Bind textures
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_RECTANGLE, r.textures[0]);
            glUniform1i(r.cubeLocBasecolor, 0);

            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_RECTANGLE, r.textures[1]);
            glUniform1i(r.cubeLocNormal, 1);

            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_RECTANGLE, r.textures[2]);
            glUniform1i(r.cubeLocAO, 2);

            glBindVertexArray(r.cubeVAO);
            glDrawElements(GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, nullptr);
        }

        // --- Draw grid ---
        {
            const float gridScale = 0.05f;
            float gridScl[16], gridMvp[16];
            mat4_scaling(gridScl, gridScale);
            mat4_multiply(gridMvp, vp_mat, gridScl);

            glUseProgram(r.gridProgram);
            glUniformMatrix4fv(r.gridLocMVP, 1, GL_FALSE, gridMvp);
            glUniform4f(r.gridLocColor, 0.3f, 0.3f, 0.35f, 1.0f);

            glBindVertexArray(r.gridVAO);
            glDrawArrays(GL_LINES, 0, r.gridVertexCount);
        }

        // --- Draw the pen (stylus mode) ---
        // Boxes with the textured cube (textures still bound from the cube
        // draw); the pressure-coloured jack + ray by re-drawing the grid's
        // first segment with a matrix that maps it onto each line.
        if (g_stylusMode) {
            glUseProgram(r.cubeProgram);
            glUniform2f(r.cubeLocTexSize, (float)r.texSizes[0][0], (float)r.texSizes[0][1]);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_RECTANGLE, r.textures[0]);
            glUniform1i(r.cubeLocBasecolor, 0);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_RECTANGLE, r.textures[1]);
            glUniform1i(r.cubeLocNormal, 1);
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_RECTANGLE, r.textures[2]);
            glUniform1i(r.cubeLocAO, 2);
            glBindVertexArray(r.cubeVAO);
            for (int i = 0; i < g_stylusDraws.boxCount; i++) {
                float mvp[16];
                mat4_multiply(mvp, vp_mat, g_stylusDraws.boxes[i].model);
                glUniformMatrix4fv(r.cubeLocMVP, 1, GL_FALSE, mvp);
                glUniformMatrix4fv(r.cubeLocModel, 1, GL_FALSE, g_stylusDraws.boxes[i].model);
                glDrawElements(GL_TRIANGLES, 36, GL_UNSIGNED_SHORT, nullptr);
            }

            // The grid's first segment (BuildGridVertices()[0..1]).
            const float segA[3] = {-10.0f, 0.0f, -10.0f};
            const float segB[3] = {-10.0f, 0.0f, 10.0f};
            glUseProgram(r.gridProgram);
            glBindVertexArray(r.gridVAO);
            for (int i = 0; i < g_stylusDraws.lineCount; i++) {
                const dxr::StylusLine &l = g_stylusDraws.lines[i];
                float m[16], mvp[16];
                dxr::StylusSegmentModel(segA, segB, l.p0, l.p1, m);
                mat4_multiply(mvp, vp_mat, m);
                glUniformMatrix4fv(r.gridLocMVP, 1, GL_FALSE, mvp);
                glUniform4f(r.gridLocColor, l.color[0], l.color[1], l.color[2], l.color[3]);
                glDrawArrays(GL_LINES, 0, 2);
            }
        }

        // --- Depth-aware cursor, app-drawn (DISPLAYXR_CURSOR_DEPTH_DRAW=app):
        // last, never occluded. In runtime mode the runtime draws it. ---
        if (g_cursorDraw.active && r.cursorVAO != 0) {
            float model[16], mvp[16];
            CursorSpriteModel(model);
            mat4_multiply(mvp, vp_mat, model);
            glDisable(GL_DEPTH_TEST);
            glUseProgram(r.gridProgram);
            glUniformMatrix4fv(r.gridLocMVP, 1, GL_FALSE, mvp);
            glUniform4f(r.gridLocColor, 1.0f, 0.85f, 0.1f, 1.0f); // display-referred amber
            glBindVertexArray(r.cursorVAO);
            glDrawArrays(GL_LINES, 0, r.cursorVertexCount);
            glEnable(GL_DEPTH_TEST);
        }
    }

    glDisable(GL_SCISSOR_TEST);
    glBindVertexArray(0);
    glUseProgram(0);
    glFlush();

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// ============================================================================
// Globals
// ============================================================================

static volatile bool g_running = true;
static NSWindow *g_window = nil;
static NSOpenGLView *g_glView = nil;
static NSOpenGLContext *g_glContext = nil;

// Input state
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
// Smooth 2D<->3D disparity ramp (displayxr-common mode_switch.h). macOS has its
// own AppXrSession/InputState, not the Windows-only XrSessionManager, so it calls
// the platform-neutral dxr::ModeSwitch::step() directly (defaults: 0.18 s).
static dxr::ModeSwitch g_modeSwitch;
// DXR_TEST_MODE_TOGGLE_S: scripted 3D<->2D toggles + per-frame ramp trace.
static dxr_test::ModeSwitchToggleKnob g_modeSwitchKnob;
static const float CAMERA_HALF_TAN_VFOV = 0.32491969623f; // tan(18deg) -> 36deg vFOV

// HUD window-space layer (XR_EXT_window_space_layer): replaces the legacy
// NSView overlay so the runtime composes the HUD via the proper extension
// path on macOS. Same constants as the other macOS test apps.
static const uint32_t HUD_PIXEL_WIDTH = 380;
static const uint32_t HUD_PIXEL_HEIGHT = 470;
static const float HUD_WIDTH_FRACTION = 0.20f;

// #1581 — DXR_TEST_QUAD=1 submits real XrCompositionLayerQuad layers so the
// GL quad pass can be judged on pixels. Default OFF: without it this app's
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
// poses tuned for an HMD land off-tile. Values match the Metal probe (#1584)
// so the two backends' atlas dumps are directly comparable.
static bool g_quadTest = false;
static bool g_quadActive = false;
static XrSwapchain g_quadSwapchain = XR_NULL_HANDLE;
static GLuint g_quadGLTexture = 0;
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
static long g_frameCounter = 0;
static const long kQuadActivationFrame = 10;

// Performance stats
static double g_avgFrameTime = 0.0;
static float g_hudUpdateTimer = 0.0f;
static uint32_t g_windowW = 1512, g_windowH = 823;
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
// macOS window creation (NSOpenGLView-backed)
// ============================================================================

@interface AppGLView : NSOpenGLView
@end

@implementation AppGLView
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

        [g_window setTitle:@"OpenGL Cube — Metal Native Compositor (External Window)"];
        [g_window setAcceptsMouseMovedEvents:YES];
        [g_window setReleasedWhenClosed:NO];

        g_windowDelegate = [[AppWindowDelegate alloc] init];
        [g_window setDelegate:g_windowDelegate];

        // Create NSOpenGLView with a core 4.1 profile context
        NSOpenGLPixelFormatAttribute attrs[] = {
            NSOpenGLPFAOpenGLProfile, NSOpenGLProfileVersion4_1Core,
            NSOpenGLPFAColorSize, 24,
            NSOpenGLPFAAlphaSize, 8,
            NSOpenGLPFADepthSize, 24,
            NSOpenGLPFADoubleBuffer,
            NSOpenGLPFAAccelerated,
            0
        };
        NSOpenGLPixelFormat *pixelFormat = [[NSOpenGLPixelFormat alloc] initWithAttributes:attrs];
        if (!pixelFormat) {
            LOG_ERROR("Failed to create NSOpenGLPixelFormat");
            return false;
        }

        g_glView = [[AppGLView alloc] initWithFrame:frame pixelFormat:pixelFormat];
        if (!g_glView) {
            LOG_ERROR("Failed to create NSOpenGLView");
            return false;
        }

        [g_glView setWantsBestResolutionOpenGLSurface:YES];
        g_glContext = [g_glView openGLContext];
        [g_glContext makeCurrentContext];

        [g_window setContentView:g_glView];
        [g_window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];

        // HUD now lives as an XR_EXT_window_space_layer composed by the runtime.

        // Pump events so the window appears
        NSEvent *event;
        while ((event = [NSApp nextEventMatchingMask:NSEventMaskAny
                                           untilDate:nil
                                              inMode:NSDefaultRunLoopMode
                                             dequeue:YES]) != nil) {
            [NSApp sendEvent:event];
        }
    }

    if (g_window == nil || g_glView == nil || g_glContext == nil) {
        LOG_ERROR("Failed to create macOS window");
        return false;
    }

    LOG_INFO("Created macOS window (%ux%u) with NSOpenGLView (GL 4.1 Core)", width, height);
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

            // Left-button camera input: AppGLView mouseDown:/mouseDragged:.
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
// Camera movement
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
    std::vector<GLuint> images; // GL texture names (GL_TEXTURE_RECTANGLE)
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
    bool hasMacosGlBinding;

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
    bool hasCursorDepthExt = false; // XR_DXR_cursor_depth (ADR-046)
    uint32_t cursorDepthSpecVersion = 0;
    // XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B):
    // DISPLAYXR_CURSOR_DEPTH_DRAW=runtime (default) | app. Runtime: chain
    // XrCursorDepthDrawInfoDXR and let the runtime draw the cursor; hide the
    // OS cursor exactly while XrCursorDepthDrawStateDXR::willDraw. App: draw
    // the crosshair ourselves from the placement.
    bool cursorDepthRuntimeDraw = false;
    // DISPLAYXR_CURSOR_DEPTH_SPRITE=custom: hand the runtime our own sprite
    // (a cyan ring with a dot) instead of its default look.
    bool cursorDepthCustomSprite = false;
    XrSwapchain cursorSpriteSwapchain = XR_NULL_HANDLE;
    PFN_xrCaptureAtlasDXR pfnCaptureAtlasEXT = nullptr;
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

    bool hasOpenGLEnable = false;
    app.hasCocoaWindowBinding = false;
    app.hasMacosGlBinding = false;
    app.hasDisplayInfoExt = false;

    LOG_INFO("Available OpenXR extensions:");
    for (auto &e : exts) {
        LOG_INFO("  %s v%u", e.extensionName, e.extensionVersion);
        if (strcmp(e.extensionName, XR_KHR_OPENGL_ENABLE_EXTENSION_NAME) == 0)
            hasOpenGLEnable = true;
        if (strcmp(e.extensionName, XR_DXR_COCOA_WINDOW_BINDING_EXTENSION_NAME) == 0)
            app.hasCocoaWindowBinding = true;
        if (strcmp(e.extensionName, XR_DXR_MACOS_GL_BINDING_EXTENSION_NAME) == 0)
            app.hasMacosGlBinding = true;
        if (strcmp(e.extensionName, XR_DXR_DISPLAY_INFO_EXTENSION_NAME) == 0)
            app.hasDisplayInfoExt = true;
        if (strcmp(e.extensionName, XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME) == 0)
            app.hasAtlasCaptureExt = true;
        if (strcmp(e.extensionName, XR_DXR_VIEW_RIG_EXTENSION_NAME) == 0)
            app.hasViewRigExt = true;
        if (g_stylusMode && strcmp(e.extensionName, XR_LOGITECH_MX_INK_STYLUS_INTERACTION_EXTENSION_NAME) == 0)
            g_hasMxInkExt = true;
        if (strcmp(e.extensionName, XR_DXR_CURSOR_DEPTH_EXTENSION_NAME) == 0) {
            app.hasCursorDepthExt = true;
            app.cursorDepthSpecVersion = e.extensionVersion;
        }
    }

    if (!app.hasMacosGlBinding) {
        LOG_ERROR("Runtime does not support XR_DXR_macos_gl_binding");
        return false;
    }
    if (!app.hasCocoaWindowBinding) {
        LOG_WARN("Runtime does not support XR_DXR_cocoa_window_binding — will create own window");
    }
    LOG_INFO("XR_DXR_display_info: %s", app.hasDisplayInfoExt ? "available" : "not available");
    LOG_INFO("XR_DXR_atlas_capture: %s", app.hasAtlasCaptureExt ? "available" : "not available");
    LOG_INFO("XR_DXR_view_rig: %s", app.hasViewRigExt ? "AVAILABLE" : "NOT FOUND");

    // Enable extensions
    std::vector<const char *> enabledExts = {XR_DXR_MACOS_GL_BINDING_EXTENSION_NAME};
    if (hasOpenGLEnable) {
        enabledExts.push_back(XR_KHR_OPENGL_ENABLE_EXTENSION_NAME);
    }
    if (app.hasCocoaWindowBinding) {
        enabledExts.push_back(XR_DXR_COCOA_WINDOW_BINDING_EXTENSION_NAME);
    }
    if (app.hasDisplayInfoExt) {
        enabledExts.push_back(XR_DXR_DISPLAY_INFO_EXTENSION_NAME);
    }
    if (app.hasAtlasCaptureExt) {
        enabledExts.push_back(XR_DXR_ATLAS_CAPTURE_EXTENSION_NAME);
    }
    if (app.hasViewRigExt) {
        enabledExts.push_back(XR_DXR_VIEW_RIG_EXTENSION_NAME);
    }
    if (g_hasMxInkExt) {
        enabledExts.push_back(XR_LOGITECH_MX_INK_STYLUS_INTERACTION_EXTENSION_NAME);
    }
    if (g_stylusMode) {
        LOG_INFO("XR_LOGITECH_mx_ink_stylus_interaction: %s", g_hasMxInkExt ? "ENABLED" : "NOT FOUND");
    }
    // XR_DXR_cursor_depth (ADR-046): on by default, DISPLAYXR_CURSOR_DEPTH=0
    // opts out (the runtime then does no cursor work at all).
    if (app.hasCursorDepthExt) {
        const char *opt = getenv("DISPLAYXR_CURSOR_DEPTH");
        if (opt != nullptr && strcmp(opt, "0") == 0) {
            app.hasCursorDepthExt = false;
        } else {
            enabledExts.push_back(XR_DXR_CURSOR_DEPTH_EXTENSION_NAME);
        }
    }
    LOG_INFO("XR_DXR_cursor_depth: %s", app.hasCursorDepthExt ? "ENABLED" : "off");
    if (app.hasCursorDepthExt) {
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
    strncpy(createInfo.applicationInfo.applicationName, "GLCubeExtOpenXR",
            XR_MAX_APPLICATION_NAME_SIZE);
    createInfo.applicationInfo.applicationVersion = 1;
    createInfo.applicationInfo.apiVersion = XR_CURRENT_API_VERSION;
    createInfo.enabledExtensionCount = (uint32_t)enabledExts.size();
    createInfo.enabledExtensionNames = enabledExts.data();

    XR_CHECK(xrCreateInstance(&createInfo, &app.instance));
    LOG_INFO("OpenXR instance created");
    LOG_INFO("XR_DXR_macos_gl_binding: enabled");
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

static bool GetGLGraphicsRequirements(AppXrSession &app)
{
    PFN_xrGetOpenGLGraphicsRequirementsKHR xrGetOpenGLGraphicsRequirementsKHR = nullptr;
    XrResult res = xrGetInstanceProcAddr(app.instance, "xrGetOpenGLGraphicsRequirementsKHR",
                                          (PFN_xrVoidFunction *)&xrGetOpenGLGraphicsRequirementsKHR);

    if (XR_FAILED(res) || xrGetOpenGLGraphicsRequirementsKHR == nullptr) {
        LOG_WARN("xrGetOpenGLGraphicsRequirementsKHR not available (using macos_gl_binding only)");
        return true;
    }

    XrGraphicsRequirementsOpenGLKHR reqs = {XR_TYPE_GRAPHICS_REQUIREMENTS_OPENGL_KHR};
    res = xrGetOpenGLGraphicsRequirementsKHR(app.instance, app.systemId, &reqs);
    if (XR_SUCCEEDED(res)) {
        LOG_INFO("OpenGL graphics requirements: min=%u.%u max=%u.%u",
                 XR_VERSION_MAJOR(reqs.minApiVersionSupported),
                 XR_VERSION_MINOR(reqs.minApiVersionSupported),
                 XR_VERSION_MAJOR(reqs.maxApiVersionSupported),
                 XR_VERSION_MINOR(reqs.maxApiVersionSupported));
    }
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

static bool CreateSession(AppXrSession &app)
{
    LOG_INFO("Creating OpenXR session with macOS GL binding + cocoa_window_binding...");

    // Get CGL context from our NSOpenGLContext
    CGLContextObj cglCtx = (CGLContextObj)[g_glContext CGLContextObj];

    XrGraphicsBindingOpenGLMacOSDXR glBinding = {};
    glBinding.type = XR_TYPE_GRAPHICS_BINDING_OPENGL_MACOS_DXR;
    glBinding.cglContext = (void *)cglCtx;
    glBinding.cglPixelFormat = nullptr;

    // Chain the cocoa window binding — pass our NSView to the runtime
    XrCocoaWindowBindingCreateInfoDXR cocoaBinding = {};
    cocoaBinding.type = XR_TYPE_COCOA_WINDOW_BINDING_CREATE_INFO_DXR;
    cocoaBinding.next = nullptr;
    cocoaBinding.viewHandle = (__bridge void *)g_glView;

    if (app.hasCocoaWindowBinding) {
        glBinding.next = &cocoaBinding;
        LOG_INFO("Chaining XR_DXR_cocoa_window_binding with NSView %p", cocoaBinding.viewHandle);
    }

    XrSessionCreateInfo sessionInfo = {XR_TYPE_SESSION_CREATE_INFO};
    sessionInfo.next = &glBinding;
    sessionInfo.systemId = app.systemId;

    XR_CHECK(xrCreateSession(app.instance, &sessionInfo, &app.session));
    LOG_INFO("Session created%s", app.hasCocoaWindowBinding ? " (with external window)" : "");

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
    // ADR-044 / INV-4.6: prefer GL_SRGB8_ALPHA8, fall back to GL_RGBA8.
    // The shaders write display-referred bytes with GL_FRAMEBUFFER_SRGB
    // off, so an `_SRGB` swapchain stores exactly the authored bytes, honestly
    // declared; the format-honest GL compositor (>= v2.21.2) reads a UNORM
    // swapchain as LINEAR and encodes it -- the old GL_RGBA8 preference came
    // out washed out there.
    int64_t selectedFormat = formats[0];
    bool haveSrgb = false, haveRgba8 = false;
    for (auto f : formats) {
        if (f == GL_SRGB8_ALPHA8) haveSrgb = true;
        if (f == GL_RGBA8) haveRgba8 = true;
    }
    if (haveSrgb) selectedFormat = GL_SRGB8_ALPHA8;
    else if (haveRgba8) selectedFormat = GL_RGBA8;
    for (auto f : formats) {
        LOG_INFO("  format 0x%llx%s", (long long)f, f == selectedFormat ? " (selected)" : "");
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

    std::vector<XrSwapchainImageOpenGLKHR> glImages(imageCount, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR});
    XR_CHECK(xrEnumerateSwapchainImages(app.swapchain.swapchain, imageCount, &imageCount,
                                         (XrSwapchainImageBaseHeader *)glImages.data()));

    app.swapchain.images.resize(imageCount);
    for (uint32_t i = 0; i < imageCount; i++) {
        app.swapchain.images[i] = glImages[i].image;
        LOG_INFO("Swapchain image %u: GL texture %u", i, glImages[i].image);
    }

    LOG_INFO("Swapchain created: %ux%u, %u images", w, h, imageCount);
    return true;
}

// ============================================================================
// #1581 — quad-layer probe texture
// ============================================================================

// Fill one static 256x256 RGBA image and hand it to a swapchain (acquire /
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
//
// Rows are authored TOP-DOWN (row 0 = the image's top) and uploaded
// ROW-REVERSED, so the GL texture's v = 1 is the top of the picture. #1581's
// GL leg: a GL swapchain image's v = 0 is its BOTTOM — that is what an app
// rendering into it through an FBO produces, what the OpenXR CTS's OpenGL
// plugin produces (it uploads a CPU image a row at a time in reverse for
// exactly this reason), and what VS_QUAD now pairs with.
//
// This probe originally uploaded TOP-DOWN and so matched VS_QUAD's old, copied
// -from-D3D `pos.y = -pos.y`. Two wrongs that cancelled: the probe read upright
// while every real GL app's quad — the CTS title and prompt labels included —
// came out upside down. The Metal probe is unaffected; a Metal texture's row 0
// really is the top, which is why the Metal shader keeps its flip.
//
// (An app that genuinely hands over a top-down image says so with
// XR_COMPOSITION_LAYER_IMAGE_LAYOUT_VERTICAL_FLIP_BIT_FB -> xrt_layer_data::flip_y,
// which the compositor honours in post_transform.)
// ============================================================================
// XR_DXR_cursor_depth v5 — a custom cursor sprite for the runtime to draw
// ============================================================================

// DISPLAYXR_CURSOR_DEPTH_SPRITE=custom: a 64x64 cyan ring with a centre dot
// (hotspot = the centre), dark-edged so it reads over the white cube. Filled
// once (acquire / fill / release); the runtime samples the last released
// image every frame, as STRAIGHT alpha. GL_SRGB8_ALPHA8 when offered: the
// bytes are display-referred. Uploaded BOTTOM row first - a GL image's top is
// its last row, which is how the runtime reads a GL sprite.
static bool CreateCursorSprite(AppXrSession &app)
{
    const uint32_t S = 64;
    uint32_t formatCount = 0;
    xrEnumerateSwapchainFormats(app.session, 0, &formatCount, nullptr);
    std::vector<int64_t> formats(formatCount);
    xrEnumerateSwapchainFormats(app.session, formatCount, &formatCount, formats.data());
    int64_t fmt = GL_RGBA8;
    for (auto f : formats) {
        if (f == GL_SRGB8_ALPHA8) fmt = GL_SRGB8_ALPHA8;
    }

    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sci.format = fmt;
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
    std::vector<XrSwapchainImageOpenGLKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR});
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
            // Row y counted from the TOP of the sprite -> GL row S-1-y.
            uint8_t *px = &buf[((size_t)(S - 1 - y) * S + x) * 4];
            // RGBA, straight alpha: cyan where the ring is, near-black rim.
            px[0] = 0;
            px[1] = (uint8_t)(220.0f * ring);
            px[2] = (uint8_t)(255.0f * ring);
            px[3] = (uint8_t)(255.0f * std::max(ring, edge));
        }
    }
    GLint prev = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
    glBindTexture(GL_TEXTURE_2D, imgs[idx].image);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)S, (GLsizei)S, GL_RGBA, GL_UNSIGNED_BYTE, buf.data());
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev);
    glFlush();

    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(app.cursorSpriteSwapchain, &ri);
    LOG_INFO("Cursor sprite swapchain created: %ux%u, format 0x%llx (cyan ring, hotspot = centre)", S, S,
             (long long)fmt);
    return true;
}

static bool CreateAndFillQuadTexture(AppXrSession &app, uint32_t size)
{
    XrSwapchainCreateInfo sci = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
    sci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    sci.format = 0x8058; // GL_RGBA8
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
    std::vector<XrSwapchainImageOpenGLKHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR});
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

    auto put = [&](uint32_t x, uint32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        uint8_t *px = buf + (size_t)y * stride + (size_t)x * 4;
        px[0] = r; px[1] = g; px[2] = b; px[3] = a;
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
            // Coloured checker base (same RGB values as the Metal probe).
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

    GLint prev = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
    glBindTexture(GL_TEXTURE_2D, imgs[idx].image);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    // ROW-REVERSED — picture row 0 (the top) lands at the texture's LAST row.
    // See the block comment: a GL swapchain image's v = 0 is its bottom.
    for (uint32_t row = 0; row < size; row++) {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, (GLint)(size - 1 - row), (GLsizei)size, 1,
                        GL_RGBA, GL_UNSIGNED_BYTE, buf + (size_t)row * stride);
    }
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev);
    g_quadGLTexture = imgs[idx].image;
    free(buf);

    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(g_quadSwapchain, &ri);
    g_quadTexSize = size;
    return true;
}

// ============================================================================
// Event handling
// ============================================================================

static void PollEvents(AppXrSession &app)
{
    XrEventDataBuffer event = {XR_TYPE_EVENT_DATA_BUFFER};
    while (xrPollEvent(app.instance, &event) == XR_SUCCESS) {
        switch (event.type) {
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
    // Stylus mode: `--stylus` flag or DXR_STYLUS=1. The extension is enabled
    // at xrCreateInstance only when asked for.
    g_stylusMode = dxr::StylusRequested(argc, (const char *const *)argv);
    signal(SIGINT, SignalHandler);
    signal(SIGTERM, SignalHandler);

    LOG_INFO("=== OpenGL Cube OpenXR (External Window, macOS) ===");

    // #1581 quad layers.
    {
        const char *e = getenv("DXR_TEST_QUAD");
        g_quadTest = (e != NULL && e[0] != '\0' && e[0] != '0');
        if (g_quadTest) {
            // The HUD is a window-space layer drawn AFTER the quads; keep it
            // off so the atlas dump is unambiguous. (It is already off by
            // default in this app — this makes the guarantee explicit.)
            g_input.hudVisible = false;
            LOG_INFO("DXR_TEST_QUAD=1 — submitting 3 XrCompositionLayerQuad layers: "
                     "(A) axis-aligned STRAIGHT, (B) yawed OPAQUE_COVER (no blend flags), "
                     "(C) LEFT-eye-only PREMULTIPLIED");
        }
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

    // Create the macOS window with OpenGL context (app-owned) on the 3D panel
    if (!CreateMacOSWindow(1512, 823, app.displayScreenLeft, app.displayScreenTop)) {
        LOG_ERROR("Failed to create macOS window");
        return 1;
    }

    // Make our context current for renderer init
    [g_glContext makeCurrentContext];

    // Initialize OpenGL renderer
    GLRenderer renderer = {};
    if (!InitRenderer(renderer)) {
        LOG_ERROR("Failed to initialize OpenGL renderer");
        return 1;
    }

    if (!GetGLGraphicsRequirements(app)) {
        LOG_ERROR("Failed to get OpenGL graphics requirements");
        return 1;
    }

    if (!CreateSession(app)) {
        LOG_ERROR("Failed to create session");
        return 1;
    }

    if (!CreateSpaces(app)) {
        LOG_ERROR("Failed to create spaces");
        return 1;
    }

    // Stylus mode: bind the MX Ink profile. Failure downgrades to the plain cube.
    if (g_stylusMode) {
        LOG_INFO("Stylus mode ENABLED (--stylus): logitech/mx_ink_stylus_logitech tip + aim + force + haptic");
        g_stylus.log = StylusLogToApp;
        if (!g_hasMxInkExt) {
            LOG_ERROR("stylus: XR_LOGITECH_mx_ink_stylus_interaction not available on this runtime");
            g_stylusMode = false;
        } else if (!dxr::StylusSetup(g_stylus, app.instance, app.session, XR_NULL_HANDLE)) {
            LOG_ERROR("stylus: setup failed - continuing without stylus mode");
            g_stylusMode = false;
        }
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
    cursor.setWindowCocoa((__bridge void *)g_glView);
    cursor.setCursorHeight(kCursorHeight);
    cursor.setWantPlacement(true); // the diagnostics below
    if (!app.cursorDepthRuntimeDraw) {
        cursor.setDrawMode(dxr::CursorDepth::DrawMode::App);
        cursor.setFootprintBodyOffset(dxr::kCursorCenteredBodyOffset); // our crosshair is centred
    } else if (app.cursorDepthCustomSprite) {
        cursor.setSprite(app.cursorSpriteSwapchain, {0.5f, 0.5f}, 0.01f); // ring: hotspot = centre, 1 cm
    }
    cursor.setRayCast([&renderer](const dxr::CursorRay &r) -> std::optional<float> {
        float t;
        return RayHitCube(r.origin, r.dir, renderer.cubeRotation, t) ? std::optional<float>(t) : std::nullopt;
    });
    if (const char *fx = getenv("DISPLAYXR_CURSOR_DEPTH_UV")) { // scripted cursor for headless verification
        float fu, fv;
        if (sscanf(fx, "%f,%f", &fu, &fv) == 2) cursor.setPointerUV(fu, fv);
    }

    // HUD window-space layer swapchain (XR_EXT_window_space_layer).
    // GL on macOS routes through the Metal native compositor with IOSurface-
    // backed textures, so the HUD swapchain images may be GL_TEXTURE_RECTANGLE
    // instead of GL_TEXTURE_2D. Detect once at init time (same trick the main
    // swapchain uses).
    XrHudSwapchain hudSwapchain;
    HudRendererMacOS hudRenderer = {};
    std::vector<GLuint> hudGLTextures;
    GLenum hudTexTarget = GL_TEXTURE_2D;
    bool hudReady = false;
    if (CreateHudSwapchain(app.session, HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT, hudSwapchain)) {
        std::vector<XrSwapchainImageOpenGLKHR> hudGL(hudSwapchain.imageCount,
            {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_KHR});
        if (XR_SUCCEEDED(xrEnumerateSwapchainImages(hudSwapchain.swapchain,
                hudSwapchain.imageCount, &hudSwapchain.imageCount,
                (XrSwapchainImageBaseHeader*)hudGL.data()))) {
            hudGLTextures.resize(hudSwapchain.imageCount);
            for (uint32_t i = 0; i < hudSwapchain.imageCount; i++) {
                hudGLTextures[i] = hudGL[i].image;
            }
            // Detect target: bind as 2D and ask for width — 0 means it's
            // actually a rectangle texture (matches the pattern used for
            // the main swapchain at line ~605).
            if (!hudGLTextures.empty()) {
                GLint prev = 0;
                glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
                glBindTexture(GL_TEXTURE_2D, hudGLTextures[0]);
                GLint w = 0;
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
                glBindTexture(GL_TEXTURE_2D, prev);
                hudTexTarget = (w > 0) ? GL_TEXTURE_2D : GL_TEXTURE_RECTANGLE;
            }
            if (InitializeHudRenderer(hudRenderer, HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT)) {
                hudReady = true;
                LOG_INFO("HUD window-space layer ready (%ux%u, %u images, format %lld, target %s)",
                    HUD_PIXEL_WIDTH, HUD_PIXEL_HEIGHT, hudSwapchain.imageCount,
                    (long long)hudSwapchain.format,
                    hudTexTarget == GL_TEXTURE_2D ? "GL_TEXTURE_2D" : "GL_TEXTURE_RECTANGLE");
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
    // mode 1 (default of app.currentModeIndex).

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
        g_frameCounter++;

        // #1581: create + fill the quad probe texture once the session runs.
        if (g_quadTest && !g_quadActive && g_frameCounter >= kQuadActivationFrame) {
            static bool quadAttempted = false;
            if (!quadAttempted) {
                quadAttempted = true;
                g_quadActive = CreateAndFillQuadTexture(app, 256);
                LOG_INFO("Quad probe texture %s (256x256, GL tex %u)",
                         g_quadActive ? "ready" : "FAILED", g_quadGLTexture);
            }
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
            const int32_t knob = g_modeSwitchKnob.poll(dt, app.currentModeIndex, app.renderingModeCount,
                                                       app.renderingModeViewCounts);
            if (knob >= 0) want = knob;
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
        renderer.cubeRotation += dt * 0.5f;

        // Make our GL context current for rendering
        [g_glContext makeCurrentContext];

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

        // Stylus mode: sync + locate the pen in the views' space.
        if (g_stylusMode) {
            dxr::StylusUpdate(g_stylus, app.session, app.localSpace, frameState.predictedDisplayTime,
                              XR_NULL_HANDLE);
            dxr::StylusBuildDraws(g_stylus, 1.0f, g_stylusDraws);
        }

        // Locate views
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
                cameraRig.ipdFactor = g_input.viewParams.ipdFactor;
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
                displayRig.ipdFactor = g_input.viewParams.ipdFactor;
                displayRig.parallaxFactor = g_input.viewParams.parallaxFactor;
                displayRig.perspectiveFactor = g_input.viewParams.perspectiveFactor;
                locateInfo.next = &displayRig;
            }
            viewState.next = &viewRigRaw;
        }

        // XR_DXR_cursor_depth (ADR-046): pointer UV, the footprint hit test
        // against the previous locate's views (a frame late, which the
        // runtime's filter absorbs), and the hint / draw-request / state
        // structs on both chains. Inert when the extension is off.
        cursor.chain(locateInfo, viewState);

        uint32_t viewCount = 0;
        xrLocateViews(app.session, &locateInfo, &viewState, (uint32_t)views.size(), &viewCount, views.data());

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
            if (placement.isActive && cursor.hint().hasContent && cursorLogged < 3) {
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
            // pose). mat4_from_xr_fov is GL [-1,1]-convention — no remap.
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

            RenderScene(renderer, app.swapchain.images[imageIndex],
                        app.swapchain.width, app.swapchain.height,
                        eyeParams.data(), eyeCount);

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
                            "cube_handle_gl_macos", tileColumns, tileRows);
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
                            dxr_capture::TriggerCaptureFlash((__bridge void*)g_glView);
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

        // Render HUD into the window-space layer swapchain (when visible).
        bool hudSubmitted = false;
        if (hudReady && g_input.hudVisible && rendered && frameState.shouldRender) {
            uint32_t hudIndex = 0;
            if (AcquireHudSwapchainImage(hudSwapchain, hudIndex)) {
                uint32_t rowPitch = 0;
                const void* pixels = RenderHudAndMap(hudRenderer, &rowPitch,
                    g_hudSessionText, g_hudModeText, g_hudPerfText, g_hudDisplayText,
                    g_hudEyeText, g_hudCameraText, g_hudStereoText, g_hudHelpText);
                if (pixels) {
                    GLint prev = 0;
                    if (hudTexTarget == GL_TEXTURE_2D) {
                        glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
                    } else {
                        glGetIntegerv(GL_TEXTURE_BINDING_RECTANGLE, &prev);
                    }
                    glBindTexture(hudTexTarget, hudGLTextures[hudIndex]);
                    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                    glTexSubImage2D(hudTexTarget, 0, 0, 0,
                        (GLsizei)HUD_PIXEL_WIDTH, (GLsizei)HUD_PIXEL_HEIGHT,
                        GL_RGBA, GL_UNSIGNED_BYTE, pixels);
                    glBindTexture(hudTexTarget, prev);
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
                    // Vulkan-vs-GL clip-Y convention slip hides, and an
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

            const XrCompositionLayerBaseHeader *layers[8] = {
                (XrCompositionLayerBaseHeader *)&projLayer
            };
            uint32_t layerCount = (rendered && frameState.shouldRender) ? 1 : 0;

            // #1581 — three quad layers, all on the one probe texture.
            XrCompositionLayerQuad quadA = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            XrCompositionLayerQuad quadB = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            XrCompositionLayerQuad quadC = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            if (layerCount > 0 && g_quadActive && g_quadSwapchain != XR_NULL_HANDLE) {
                XrSwapchainSubImage sub = {};
                sub.swapchain = g_quadSwapchain;
                sub.imageRect.offset = {0, 0};
                sub.imageRect.extent = {(int32_t)g_quadTexSize, (int32_t)g_quadTexSize};
                sub.imageArrayIndex = 0;

                // Everything is sized and placed in units of the CANVAS, not
                // in absolute metres: a 3D display's Kooima frustum is narrow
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
                // oxr_session_frame_end's handle_space HEAD-RELATIVE, but
                // every other layer pose — and the projection view poses the
                // camera is built from — is resolved into the head xdev's
                // TRACKING frame, in which the head sits ~1.6 m up. So a
                // VIEW-space quad lands ~1.6 m below everything else and falls
                // straight out of the frustum. This is a pre-existing
                // cross-backend space bug (#1584 confirmed it on Metal, and
                // D3D11 has it too), not a #1581 regression, and it belongs
                // with #1580's camera/space work. Using VIEW here would test
                // that bug instead of the quad pass.
                quadC.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
                quadC.space = app.localSpace;
                quadC.eyeVisibility = XR_EYE_VISIBILITY_LEFT;
                quadC.subImage = sub;
                quadC.pose.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
                quadC.pose.position = {-0.379f * cw, -0.311f * ch, 0.0f};
                quadC.size = {kQuadFracC * ch, kQuadFracC * ch};
                layers[layerCount++] = (XrCompositionLayerBaseHeader *)&quadC;
            }

            XrFrameEndInfo endInfo = {XR_TYPE_FRAME_END_INFO};
            endInfo.displayTime = frameState.predictedDisplayTime;
            endInfo.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            endInfo.layerCount = layerCount;
            endInfo.layers = layers;

            xrEndFrame(app.session, &endInfo);
        }

        // FPS tracking
        g_avgFrameTime = g_avgFrameTime * 0.95 + dt * 0.05;

        // Refresh cached HUD section strings (consumed each frame by RenderHudAndMap).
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
            snprintf(buf, sizeof(buf), "%s (OpenGL)\nSession: %s",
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
                "XR_DXR_cocoa_window_binding: %s (OpenGL)\nMode: %s (%s)%s\nKooima: %s",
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
    if (app.cursorSpriteSwapchain != XR_NULL_HANDLE)
        xrDestroySwapchain(app.cursorSpriteSwapchain);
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

    LOG_INFO("Clean shutdown complete");
    return 0;
}
