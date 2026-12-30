// Copyright 2025, The DisplayXR Project
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief  Native OpenGL compositor — direct GL rendering, no interop.
 *
 * Creates GL texture swapchains, renders atlas output, presents
 * to window. Supports Windows (WGL), Android (EGL), macOS (CGL).
 *
 * @author David Fattal
 * @ingroup comp_gl
 */

#include "comp_gl_compositor.h"
#ifdef _WIN32
#include "d3d11/comp_d3d11_window.h"
#endif

#include "util/comp_cursor_look.h"
#include "util/comp_layer_accum.h"
// Multi-screen #1883: the painted-partition type the repaint snapshot carries
// (declarations only; the segment path itself is Windows-only).
#include "util/comp_segments.h"
// #1581 quad layers: the shared per-view camera (#1580) and the N-view
// LEFT/RIGHT eye-visibility rule.
#include "util/comp_layer_view_camera.h"
#include "util/comp_render_helpers.h"
// #1513 — the shared acquire/wait/release bookkeeping and the static-image
// count rule. Header-only (no Vulkan), so it costs no comp_util link.
#include "util/comp_swapchain_ring.h"
#ifdef XRT_OS_WINDOWS
#include "util/comp_display_refresh_win.h"
#include "util/comp_texture_target_win32.h"   // ADR-060 texture target binding (#2721)
#include "util/comp_texture_target_drag_snap_win32.h" // #2725: drag snap of the reference window
#include "util/comp_dp_windowless_gl.h"       // ADR-060 windowless DP rule (#2721)
#include "util/comp_texture_target_screens.h" // ADR-060 coverage of the 3D screen (#2721)
// #918 Phase 3 — the shared `weave placement:` line, plus the canonical reason
// tokens. Header-only from comp_xbridge: this compositor has NO output-device
// split (ADR-037 §5 — OpenGL exposes no device-selection API at all), so it
// never links the transport, it only names itself the way the split paths do.
#include "d3d/d3d_weave_placement.h"
#include "comp_split_gate.h"
// Multi-screen M6 (ADR-047 D2): a window spanning monitors is woven per
// segment, each by its own screen's DP, and (M3) each segment gets its own
// views — routed into the atlas as a mosaic.
#include "comp_gl_segments.h"
#include "util/comp_segments_gl.h"
#include "util/comp_segments_route.h"
#include "util/comp_segments_view_size.h"
#ifdef XRT_GL_HUB
// #2317 P3: the GL shim onto the D3D11 hub (default; DXR_HUB=0 kills). The atlas renders into
// a D3D11 deposit on the GL context's adapter; the hub weaves and presents it.
#include "comp_gl_deposit.h"
#include "hub_d3d11/comp_hub_d3d11.h"
#include "hub_d3d11/comp_hub_d3d11_handoff.h"
#endif
#endif

#include "xrt/xrt_device.h"
#include "xrt/xrt_display_metrics.h"
#include "xrt/xrt_display_processor_gl.h"
#include "xrt/xrt_handles.h"
#include "xrt/xrt_stereo_camera.h"
#include "xrt/xrt_config_build.h"
#include "xrt/xrt_config_os.h"
#include "xrt/xrt_limits.h"
#include "xrt/xrt_system.h"

#include "os/os_threading.h"

#include "util/u_rendering_modes.h"
#include "util/u_logging.h"
#include "util/u_window_visibility.h"
// #1589/#1610: the two shared colour decisions — the fast-path predicate and
// the escape hatch. Backend-neutral by design; see its file comment.
#include "util/u_color_encoding.h"
#include "util/u_setting.h"
#include "util/u_weave_scope.h"
#include "util/u_misc.h"
#include "util/u_tiling.h"
#include "util/u_canvas.h"
#include "util/u_capture_intent.h"
#include "util/u_cursor_depth.h"
#include "util/u_repaint_gate.h"
#include "util/u_fill_thread_win.h"
#include "util/u_image_capture.h"
#include "util/u_time.h"
#include "util/u_hud.h"
#include <displayxr_mcp/mcp_capture.h>

// STB_IMAGE_WRITE_STATIC scopes the stbi_write_* symbols to this TU so
// we can safely implement stb in multiple compositors that link into
// the same binary (metal, gl, d3d11, d3d11_service).
#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#include "os/os_time.h"
#include "util/u_eye_history.h" // N6 Part 1 (#2144): eyes sampled at a target time
#include <sys/stat.h>
#ifndef XRT_OS_WINDOWS
#include <unistd.h>
#endif
#include "os/os_threading.h"
#include "math/m_api.h"

#ifdef XRT_BUILD_DRIVER_QWERTY
#include "qwerty_interface.h"
#endif

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <ctype.h>
// #1602: std::isinf, for the equirect2 "+INFINITY radius means as far away as
// possible" case the shader spells as a zero radius.
#include <cmath>

#ifdef XRT_OS_WINDOWS
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif


// GL function loading via GLAD (cross-platform)
#ifdef XRT_OS_WINDOWS
#include "ogl/ogl_api.h"
#include "ogl/wgl_api.h"
#include <d3d11.h>
#include <dxgi1_3.h>     // CreateDXGIFactory2, IDXGISwapChain1, CreateSwapChainForComposition
#include <dcomp.h>       // DirectComposition (transparent GL present path)
#include <dwmapi.h>      // DwmFlush (late-weave pacing — no DXGI stats on GL)
#pragma comment(lib, "dwmapi.lib")
#include <d3dcompiler.h> // D3DCompile (inline blit shader for the DComp present path)
// ADR-037 §2 render-adapter resolver — the shared one (#1161). The GL interop
// devices consult it rather than growing a second placement rule (#1159).
#include "d3d/d3d_render_adapter.hpp"
// GUID for ID3D11Texture2D (needed for OpenSharedResource in C)
static const IID IID_ID3D11Texture2D_local = {
    0x6f15aaf2, 0xd208, 0x4e89,
    {0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c}};
#elif defined(XRT_OS_ANDROID)
#include "ogl/ogl_api.h"
#include "ogl/egl_api.h"
#elif defined(__APPLE__)
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl3.h>
#include "comp_gl_window_macos.h"
#endif

/*
 * #1610 — glCopyImageSubData where the platform's GL header stops at 4.1.
 *
 * The two loaders this file has are not the same shape. Windows and Android go
 * through GLAD (`ogl/ogl_api.h`, generated for `gl:core=4.6`), which DECLARES
 * every entry point up to 4.6 and leaves the pointer NULL when the live context
 * does not provide it — so `glCopyImageSubData == NULL` is already exactly the
 * capability test gl_ensure_compose_target() wants. macOS has no loader at all:
 * it links straight against OpenGL.framework through <OpenGL/gl3.h>, whose
 * ceiling is OpenGL 4.1, so GL 4.3's glCopyImageSubData is not declared and the
 * runtime refusal designed for that very platform never got to run — the file
 * did not compile (PR #1705).
 *
 * So macOS gets the same CONTRACT by hand: one file-scope pointer, resolved
 * once at init, NULL when the platform does not have it. The #define keeps the
 * GL spelling at every call site, so there is exactly ONE name for this entry
 * point in the file and the capability test reads identically on all three
 * platforms.
 */
#if defined(__APPLE__)
#include <dlfcn.h>
typedef void (*PFN_dxr_glCopyImageSubData)(GLuint srcName,
                                           GLenum srcTarget,
                                           GLint srcLevel,
                                           GLint srcX,
                                           GLint srcY,
                                           GLint srcZ,
                                           GLuint dstName,
                                           GLenum dstTarget,
                                           GLint dstLevel,
                                           GLint dstX,
                                           GLint dstY,
                                           GLint dstZ,
                                           GLsizei srcWidth,
                                           GLsizei srcHeight,
                                           GLsizei srcDepth);
static PFN_dxr_glCopyImageSubData dxr_glCopyImageSubData = NULL;
#define glCopyImageSubData dxr_glCopyImageSubData

/*!
 * Resolve the post-4.1 entry points this file uses. There is one, and on Apple
 * it is expected to stay NULL: that GL caps at 4.1 and exports no 4.3 symbol,
 * which is precisely the case gl_ensure_compose_target() refuses on. Written as
 * a lookup rather than a hardcoded NULL so the day a platform does export it,
 * the compose path lights up without a code change.
 */
static void
gl_load_post_41_entry_points(void)
{
	static bool tried = false;
	if (tried) {
		return;
	}
	tried = true;
	dxr_glCopyImageSubData = (PFN_dxr_glCopyImageSubData)dlsym(RTLD_DEFAULT, "glCopyImageSubData");
}
#else
//! GLAD already resolved these against the live context; nothing to do.
static inline void
gl_load_post_41_entry_points(void)
{}
#endif

/*
 * WGL_NV_DX_interop2 function types (loaded dynamically via wglGetProcAddress)
 */
#ifdef XRT_OS_WINDOWS
typedef BOOL(WINAPI *PFN_wglDXSetResourceShareHandleNV)(void *dxObject, HANDLE shareHandle);
typedef HANDLE(WINAPI *PFN_wglDXOpenDeviceNV)(void *dxDevice);
typedef BOOL(WINAPI *PFN_wglDXCloseDeviceNV)(HANDLE hDevice);
typedef HANDLE(WINAPI *PFN_wglDXRegisterObjectNV)(HANDLE hDevice, void *dxObject,
                                                   GLuint name, GLenum type, GLenum access);
typedef BOOL(WINAPI *PFN_wglDXUnregisterObjectNV)(HANDLE hDevice, HANDLE hObject);
typedef BOOL(WINAPI *PFN_wglDXLockObjectsNV)(HANDLE hDevice, GLint count, HANDLE *hObjects);
typedef BOOL(WINAPI *PFN_wglDXUnlockObjectsNV)(HANDLE hDevice, GLint count, HANDLE *hObjects);

#define WGL_ACCESS_READ_WRITE_NV 0x0001
#endif


/*
 *
 * Constants
 *
 */

//! Sized off the shared ring so the texture array and the bookkeeping cannot
//! disagree about how many images a swapchain can hold (#1513).
#define GL_SWAPCHAIN_MAX_IMAGES COMP_SWAPCHAIN_MAX_IMAGES
#ifndef GL_MAX_LAYERS
#define GL_MAX_LAYERS 16
#endif

// Default window dimensions
#define GL_DEFAULT_WIDTH 2560
#define GL_DEFAULT_HEIGHT 1440


/*
 *
 * GL swapchain
 *
 */

struct comp_gl_swapchain
{
	//! Must be first — state tracker casts to xrt_swapchain_gl to read images[].
	struct xrt_swapchain_gl base;

	GLuint textures[GL_SWAPCHAIN_MAX_IMAGES];
	uint32_t image_count;
	struct xrt_swapchain_create_info info;

	//! GL texture target: GL_TEXTURE_2D for single-layer swapchains,
	//! GL_TEXTURE_2D_ARRAY for layered (arraySize>1) swapchains.
	GLenum target;

	//! Per-image acquire/wait/release state. See util/comp_swapchain_ring.h.
	struct comp_swapchain_ring ring;
};

static inline struct comp_gl_swapchain *
gl_swapchain(struct xrt_swapchain *xsc)
{
	return (struct comp_gl_swapchain *)xsc;
}


/*
 *
 * GLSL shaders (embedded)
 *
 */

static const char *VS_FULLSCREEN_QUAD =
    "#version 330 core\n"
    "out vec2 v_uv;\n"
    "uniform float u_flip_y;\n" // 0.0 = normal, 1.0 = flip Y (for IOSurface)
    "void main() {\n"
    "    float x = float((gl_VertexID & 1) << 2);\n"
    "    float y = float((gl_VertexID & 2) << 1);\n"
    "    float uv_y = y * 0.5;\n"
    "    v_uv = vec2(x * 0.5, mix(uv_y, 1.0 - uv_y, u_flip_y));\n"
    "    gl_Position = vec4(x - 1.0, y - 1.0, 0.0, 1.0);\n"
    "}\n";

//! Fragment shader: blit single texture to screen.
//!
//! u_color_scale / u_color_bias is the same `color * scale + bias` channel the
//! quad shaders end in. Nothing here implements
//! XR_KHR_composition_layer_color_scale_bias yet; the channel exists so
//! comp_layer_blend_fold_opaque_cover() can make this shader emit alpha = 1 for
//! a COMP_LAYER_BLEND_OPAQUE_COVER draw (#1621) — no fixed-function blend
//! factor can synthesise a constant one. Seeded to identity right after link
//! (gl_seed_blit_color_identity) so every other blit call site is unaffected,
//! and restored to identity by the only loop that ever changes it.
static const char *FS_BLIT =
    "#version 330 core\n"
    "in vec2 v_uv;\n"
    "out vec4 fragColor;\n"
    "uniform sampler2D u_texture;\n"
    "uniform vec4 u_src_rect;\n" // x, y, w, h in normalized coords
    "uniform vec4 u_color_scale;\n"
    "uniform vec4 u_color_bias;\n"
    "void main() {\n"
    "    vec2 uv = u_src_rect.xy + v_uv * u_src_rect.zw;\n"
    "    fragColor = texture(u_texture, uv) * u_color_scale + u_color_bias;\n"
    "}\n";

//! Fragment shader: blit one layer of an ARRAY texture to the atlas. Under
//! single-pass-instanced the app submits ONE arraySize>1 (GL_TEXTURE_2D_ARRAY)
//! swapchain with per-view imageArrayIndex 0 (left) / 1 (right); u_layer selects
//! the slice. This is the GL analog of the D3D12 #656 / D3D11 array fix — a plain
//! sampler2D always views layer 0 (flat output).
static const char *FS_BLIT_ARRAY =
    "#version 330 core\n"
    "in vec2 v_uv;\n"
    "out vec4 fragColor;\n"
    "uniform sampler2DArray u_texture;\n"
    "uniform vec4 u_src_rect;\n"    // x, y, w, h in normalized coords
    "uniform float u_layer;\n"      // array slice (imageArrayIndex)
    "uniform vec4 u_color_scale;\n" // see FS_BLIT
    "uniform vec4 u_color_bias;\n"
    "void main() {\n"
    "    vec2 uv = u_src_rect.xy + v_uv * u_src_rect.zw;\n"
    "    fragColor = texture(u_texture, vec3(uv, u_layer)) * u_color_scale + u_color_bias;\n"
    "}\n";

//! Vertex shader: positioned quad for window-space layers.
//! Takes uniform position/size in NDC.
//! v_uv.y is flipped: top of NDC rect samples UV.y=0 (top of texture),
//! bottom samples UV.y=1. WS-layer source textures land in GL via
//! glTexSubImage2D in top-down memory order (CG/D2D bitmap layout, row 0 =
//! top of image), so UV.y=0 is the top. Without the flip the HUD renders
//! upside-down on the atlas (then sim_display passes that inversion straight
//! through to screen).
static const char *VS_WINDOW_SPACE =
    "#version 330 core\n"
    "out vec2 v_uv;\n"
    "uniform vec4 u_rect;\n" // x, y, w, h in NDC [-1,1]
    "void main() {\n"
    "    float x = float((gl_VertexID & 1) << 1) - 1.0;\n" // -1 or 1
    "    float y = float((gl_VertexID & 2)) - 1.0;\n"       // -1 or 1
    "    v_uv = vec2((x + 1.0) * 0.5, (1.0 - y) * 0.5);\n"
    "    gl_Position = vec4(u_rect.x + (x * 0.5 + 0.5) * u_rect.z,\n"
    "                       u_rect.y + (y * 0.5 + 0.5) * u_rect.w,\n"
    "                       0.0, 1.0);\n"
    "}\n";

//! Fragment shader: textured quad with alpha.
static const char *FS_TEXTURED =
    "#version 330 core\n"
    "in vec2 v_uv;\n"
    "out vec4 fragColor;\n"
    "uniform sampler2D u_texture;\n"
    "uniform vec4 u_src_rect;\n" // x, y, w, h in texture coords
    "void main() {\n"
    "    vec2 uv = u_src_rect.xy + v_uv * u_src_rect.zw;\n"
    "    fragColor = texture(u_texture, uv);\n"
    "}\n";

/*
 * #1581 — XrCompositionLayerQuad. GLSL port of `shaders/layer_quad.vert` +
 * `shaders/layer_shared.frag` (the same pair the D3D11 renderer and the Metal
 * compositor draw quads with): a world-placed 1×1 quad centred on the origin,
 * scaled by the layer size in the model matrix, emitted as a 4-vertex triangle
 * strip generated from `gl_VertexID`.
 *
 * ── Y CONVENTION — the TEXTURE origin, and the CLIP-space origin ──
 *
 * Two INDEPENDENT conventions, and GL differs from D3D on exactly one of them.
 *
 *   - THE TEXTURE ORIGIN — where GL genuinely is the odd one out.
 *     `shaders/layer_quad.vert` and both D3D quad vertex shaders pair uv
 *     `v = 0` with the quad's TOP edge (D3D11 spells it `pos.y = -pos.y`,
 *     D3D12 bakes it into its uv table), because a D3D texture's row 0 IS the
 *     top of the image. A GL swapchain image is a plain GL texture the app
 *     renders into through an FBO, so its row 0 is the BOTTOM of the image and
 *     `v = 1` is the top. That quad-local flip is therefore exactly wrong
 *     here, and this shader does NOT carry it: uv `v` runs with the quad's
 *     +Y.
 *
 *     The projection blit is the oracle. It maps the bottom of the tile to
 *     `v = 0` (VS_FULLSCREEN_QUAD, `u_flip_y` pinned to 0 at the atlas pass)
 *     and is right on the panel, so a quad sampling the same kind of
 *     swapchain must agree with it or the two disagree about which way is up
 *     for the SAME world pose. #1581 shipped with the D3D flip copied over
 *     verbatim: every quad's texture — the CTS title and the "Press Select"
 *     prompt above all — came out upside down, while the quad's PLACEMENT,
 *     symmetric about its own centre, still measured right. A placement
 *     measurement cannot see this bug; only reading the label can.
 *   - The PROJECTION's clip convention. `math_matrix_4x4_projection_vulkan_infinite_reverse`
 *     is Y-DOWN (`a22 < 0`, Vulkan's NDC `+y` is the BOTTOM of the
 *     framebuffer); `math_matrix_4x4_projection_d3d_infinite_reverse` is the
 *     Y-UP twin (`a22 > 0`) — the two are exact Y-negations sharing one body.
 *     **GL takes the D3D one**, because GL's NDC `+y` is the TOP of the
 *     viewport, exactly like D3D's, D3D12's and Metal's.
 *
 * "GL's framebuffer origin is bottom-left, so its CLIP Y must be the odd one
 * out too" is the trap. The framebuffer-origin convention and the NDC
 * convention are independent: GL's `glViewport` measures from the bottom AND
 * its NDC `+y` is up, which is self-consistent, and leaves Vulkan as the only
 * Y-DOWN clip space of the five backends. The bottom-left framebuffer origin
 * pays out in the TEXTURE bullet above, not this one.
 *
 * Proven on sim_display with `DXR_TEST_QUAD=1` (823 px tile, canvas
 * 0.3012 × 0.1640 m, per-view fov L/R/U/D (-0.198, 0.292, -0.025, -0.290) rad —
 * strongly asymmetric, which is what makes the check discriminating): quad A's
 * centre lands at **289.0 px** measured against **289.7 px** predicted from
 * what `xrLocateViews` handed the app. Swapping in the Y-DOWN Vulkan helper
 * and changing nothing else moves it to **533.0 px** — the exact mirror about
 * the tile's horizontal centre line (411.5 ± 122), with x unchanged. That is
 * invisible under the legacy symmetric ±45° camera with a quad near y=0, and
 * gross under a real asymmetric Kooima fov: the #1580 defect.
 *
 * (An earlier revision of this pass used the Vulkan helper plus a
 * `clip.y = -clip.y` in this shader and measured bit-identically at 289.0. The
 * D3D helper is the same transform with the negation folded into the matrix,
 * and is the form #1580 made canonical for every Y-up backend — prefer it, so
 * the convention lives in one place instead of in five shaders.)
 */
static const char *VS_QUAD =
    "#version 330 core\n"
    "out vec2 v_uv;\n"
    "uniform mat4 u_mvp;\n"
    "uniform vec4 u_post_transform;\n" // xy = uv offset, zw = uv scale
    "void main() {\n"
    "    vec2 corners[4] = vec2[4](vec2(0.0, 0.0), vec2(0.0, 1.0),\n"
    "                              vec2(1.0, 0.0), vec2(1.0, 1.0));\n"
    "    vec2 in_uv = corners[gl_VertexID % 4];\n"
    // No quad-local Y negation: a GL texture's v = 1 IS the top of the image,
    // so uv v runs WITH the quad's +Y. The D3D shaders' `pos.y = -pos.y`
    // belongs to their top-left texture origin — see the block comment above.
    "    vec2 pos = in_uv - 0.5;\n"
    // u_mvp carries the Y-UP (D3D-convention) projection — see the block
    // comment above; no clip-space negation here.
    "    gl_Position = u_mvp * vec4(pos, 0.0, 1.0);\n"
    "    v_uv = in_uv * u_post_transform.zw + u_post_transform.xy;\n"
    "}\n";

//! Fragment shader: quad layer (#1581). color_scale/color_bias are
//! XR_KHR_composition_layer_color_scale_bias; identity when the layer does not
//! set XRT_LAYER_COMPOSITION_COLOR_BIAS_SCALE.
static const char *FS_QUAD =
    "#version 330 core\n"
    "in vec2 v_uv;\n"
    "out vec4 fragColor;\n"
    "uniform sampler2D u_texture;\n"
    "uniform vec4 u_color_scale;\n"
    "uniform vec4 u_color_bias;\n"
    "void main() {\n"
    "    fragColor = texture(u_texture, v_uv) * u_color_scale + u_color_bias;\n"
    "}\n";

//! Quad-layer fragment shader for LAYERED (arraySize>1) swapchains — the
//! sampler2DArray twin of FS_QUAD, selected per-draw by `subImage.imageArrayIndex`
//! exactly as FS_BLIT_ARRAY is for projection tiles.
static const char *FS_QUAD_ARRAY =
    "#version 330 core\n"
    "in vec2 v_uv;\n"
    "out vec4 fragColor;\n"
    "uniform sampler2DArray u_texture;\n"
    "uniform float u_layer;\n"
    "uniform vec4 u_color_scale;\n"
    "uniform vec4 u_color_bias;\n"
    "void main() {\n"
    "    fragColor = texture(u_texture, vec3(v_uv, u_layer)) * u_color_scale + u_color_bias;\n"
    "}\n";

/*
 * #1602 — `XR_KHR_composition_layer_equirect2`, the GLSL twin of the HLSL in
 * d3d_shared/comp_equirect2_shaders.h that all three D3D legs compile.
 *
 * ── WHY A TWIN AND NOT A SHARE ──
 *
 * The three D3D paths share ONE text because they share ONE language; GL cannot
 * join them, so the ray/sphere march is transliterated here line for line and
 * the two texts are meant to be diff-read side by side. Every deliberate
 * divergence is called out in a comment below with the convention that forces
 * it; anything NOT commented is meant to be identical, and a difference there is
 * a bug in this file. (vk_native has a third expression of the same math in
 * shaders/layer.comp's `do_equirect2` — a COMPUTE squash over a UBO array, not a
 * per-layer draw — which is why it could not be reused either.)
 *
 * ── THE CONSTANTS ARE `Equirect2LayerConstants`, FIELD FOR FIELD ──
 *
 * D3D pushes one 160-byte block; GL has no constant buffer in this file (every
 * other program here uses loose uniforms) so the same fields arrive as
 * individual uniforms, split across the two stages by who reads them:
 *
 *   HLSL `cbuffer LayerCB`            GLSL uniform                      stage
 *   ----------------------------      ----------------------------      -----
 *   float4x4 mv_inverse               mat4  u_mv_inverse                VS
 *   float4   to_tangent               vec4  u_to_tangent                VS
 *   float4   post_transform           vec4  u_post_transform            FS
 *   float4   color_scale              vec4  u_color_scale               FS
 *   float4   color_bias               vec4  u_color_bias                FS
 *   float    radius                   float u_radius                    FS
 *   float    central_horizontal_angle float u_central_horizontal_angle   FS
 *   float    upper_vertical_angle     float u_upper_vertical_angle       FS
 *   float    lower_vertical_angle     float u_lower_vertical_angle       FS
 *   float4   array_params (x = slice) float u_layer (ARRAY variant only)  FS
 *
 * The matrix needs no transpose on the way in: an HLSL `float4x4` in a constant
 * buffer is column-major and `mul(M, v)` is M·v, which is exactly
 * `glUniformMatrix4fv(..., GL_FALSE, m.v)` plus `M * v` — the same pairing
 * VS_QUAD's `u_mvp` already relies on. `mat3(u_mv_inverse)` is HLSL's
 * `(float3x3)mv_inverse`: the upper-left 3×3 in both languages.
 *
 * ── THE ONE DIVERGENCE: the TEXTURE origin (see VS_QUAD's block comment) ──
 *
 * A D3D texture's row 0 is the TOP of the picture; a GL swapchain image's row 0
 * is its BOTTOM. The HLSL pixel shader's `sample_point.y` runs 0 at the TOP of
 * the sphere section (small `lat` is UP), which pairs correctly with a D3D
 * texture and is exactly wrong here — so this fragment shader flips it, at the
 * one line marked below. That is the same correction VS_QUAD makes by DROPPING
 * the D3D shaders' `pos.y = -pos.y`; equirect2 has no geometry to re-pair, so
 * the flip has to land on the sampled coordinate instead.
 *
 * Folding the flip into `u_post_transform` on the CPU (`y += h; h = -h`, which
 * is what `flip_y` does) is algebraically the SAME map — (1-s)·h + y ==
 * (y+h) - s·h — so it is a free choice, and the shader is where it belongs:
 * the uniforms then keep `Equirect2LayerConstants`' semantics unchanged, and a
 * reader diffing the two texts sees the divergence rather than having to find
 * it in the C++.
 *
 * ── CLIP SPACE NEEDS NO DIVERGENCE ──
 *
 * The `[0,1] -> NDC` map is copied verbatim, including its `1.0 - uv.y * 2.0`:
 * GL's NDC +y is the TOP of the viewport exactly as D3D's is (only Vulkan is
 * Y-down), and this shader builds no projection matrix at all — rays come from
 * `mv_inverse` + `to_tangent` — so the #1580 handedness question that VS_QUAD's
 * MVP had to answer never arises.
 */
static const char *VS_EQUIRECT2 =
    "#version 330 core\n"
    "out vec3 v_camera_position;\n"
    "out vec3 v_camera_ray;\n"
    "uniform mat4 u_mv_inverse;\n"
    "uniform vec4 u_to_tangent;\n"
    "void main() {\n"
    "    vec2 positions[4] = vec2[4](vec2(0.0, 0.0), vec2(0.0, 1.0),\n"
    "                                vec2(1.0, 0.0), vec2(1.0, 1.0));\n"
    "    vec2 uv = positions[gl_VertexID % 4];\n"
    // Camera position in the layer's MODEL space.
    "    v_camera_position = (u_mv_inverse * vec4(0.0, 0.0, 0.0, 1.0)).xyz;\n"
    // [0..1] to tangent lengths at the unit plane, then flip Y for the OpenXR
    // coordinate system. Normalized in the fragment shader, as in the HLSL.
    "    vec2 tangent_factors = uv * u_to_tangent.zw + u_to_tangent.xy;\n"
    "    vec3 ray_in_view_space = vec3(tangent_factors.x, -tangent_factors.y, -1.0);\n"
    "    v_camera_ray = mat3(u_mv_inverse) * ray_in_view_space;\n"
    // uv.y == 0 is the frustum's DOWN edge and yields a ray pointing UP, so it
    // must map to NDC +1 (viewport TOP) for the vertex position to agree with
    // its own ray. Identical to the HLSL — GL's NDC is Y-up like D3D's.
    "    gl_Position = vec4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);\n"
    "}\n";

//! The equirect2 ray/sphere march. `#define DXR_EQ2_ARRAY` is not available in
//! a GLSL string the way HLSL's `defines` parameter is, so the two sampler
//! variants are assembled from THIS body plus a per-variant preamble and sample
//! line (FS_EQUIRECT2 / FS_EQUIRECT2_ARRAY below) — the same one-copy-of-the-math
//! rule the HLSL's `DXR_LAYERED` #ifdef keeps.
static const char *FS_EQUIRECT2_BODY =
    "const float PI = 3.14159265359;\n"
    "vec2 sphere_intersect(vec3 ray_origin, vec3 ray_direction, vec3 sphere_center, float r) {\n"
    "    vec3 ray_sphere_diff = ray_origin - sphere_center;\n"
    "    float B = dot(ray_sphere_diff, ray_direction);\n"
    "    vec3 QC = ray_sphere_diff - B * ray_direction;\n"
    "    float H = r * r - dot(QC, QC);\n"
    "    if (H < 0.0) {\n"
    "        return vec2(-1.0, -1.0);\n" // No intersection
    "    }\n"
    "    H = sqrt(H);\n"
    "    return vec2(-B - H, -B + H);\n"
    "}\n"
    "void main() {\n"
    "    vec3 ray_origin = v_camera_position;\n"
    "    vec3 ray_dir = normalize(v_camera_ray);\n"
    "    vec3 dir_from_sph;\n"
    // The CPU spells +INFINITY as a zero radius.
    "    if (u_radius == 0.0) {\n"
    "        dir_from_sph = ray_dir;\n"
    "    } else {\n"
    "        vec2 distances = sphere_intersect(ray_origin, ray_dir, vec3(0.0, 0.0, 0.0), u_radius);\n"
    // The ray misses the sphere: this fragment is not part of the layer.
    // DISCARD, never "write transparent black" — see the note at the foot.
    "        if (distances.y < 0.0) {\n"
    "            discard;\n"
    "        }\n"
    "        vec3 pos = ray_origin + (ray_dir * distances.y);\n"
    "        dir_from_sph = normalize(pos);\n"
    "    }\n"
    // Spherical coordinates. GLSL's two-argument atan(y, x) is HLSL's
    // atan2(y, x), same argument order.
    "    float lon = atan(dir_from_sph.x, -dir_from_sph.z) / (2.0 * PI) + 0.5;\n"
    "    float lat = acos(dir_from_sph.y) / PI;\n"
    "    float chan = u_central_horizontal_angle / (PI * 2.0);\n"
    // Normalize [0, 2pi] to [0, 1]
    "    float uhan = 0.5 + chan / 2.0;\n"
    "    float lhan = 0.5 - chan / 2.0;\n"
    // Normalize [-pi/2, pi/2] to [0, 1]
    "    float uvan = u_upper_vertical_angle / PI + 0.5;\n"
    "    float lvan = u_lower_vertical_angle / PI + 0.5;\n"
    "    if (lat < uvan && lat > lvan && lon < uhan && lon > lhan) {\n"
    // Map the configured display region to the whole texture.
    "        vec2 ll_offset = vec2(lhan, lvan);\n"
    "        vec2 ll_extent = vec2(uhan - lhan, uvan - lvan);\n"
    "        vec2 sample_point = (vec2(lon, lat) - ll_offset) / ll_extent;\n"
    // THE ONE DIVERGENCE FROM THE HLSL. sample_point.y == 0 is the TOP of the
    // sphere section (small lat is UP); a GL swapchain image's v == 1 is the
    // top of the picture, so the section's top must sample v == 1. Without
    // this the whole layer is vertically mirrored — see the block comment.
    "        sample_point.y = 1.0 - sample_point.y;\n"
    "        vec2 uv_sub = sample_point * u_post_transform.zw + u_post_transform.xy;\n"
    "        fragColor = DXR_EQ2_SAMPLE(uv_sub) * u_color_scale + u_color_bias;\n"
    "    } else {\n"
    /*
     * OUTSIDE the layer's angular extent, and this is the one that bites.
     *
     * An equirect2 layer paints only the sphere section it covers, so it is a
     * SUB-RECT of the tile: it may mark the tile composited, but it can never
     * be the tile's base. An unflagged layer resolves to OPAQUE_COVER, whose
     * blend state has blending DISABLED — so writing (0,0,0,0) here would not
     * be a no-op, it would OVERWRITE the destination and erase whatever the
     * tile already held everywhere the section does not reach. On a narrow
     * centralHorizontalAngle that is most of the tile (CTS Equirect2 5/6).
     *
     * `discard` is correct in every mode, not just that one: under both
     * blended modes a source of (0,0,0,0) was already a no-op.
     */
    "        discard;\n"
    "    }\n"
    "}\n";

//! Non-layered variant: plain sampler2D.
static const char *FS_EQUIRECT2_PREAMBLE =
    "#version 330 core\n"
    "in vec3 v_camera_position;\n"
    "in vec3 v_camera_ray;\n"
    "out vec4 fragColor;\n"
    "uniform sampler2D u_texture;\n"
    "uniform vec4 u_post_transform;\n"
    "uniform vec4 u_color_scale;\n"
    "uniform vec4 u_color_bias;\n"
    "uniform float u_radius;\n"
    "uniform float u_central_horizontal_angle;\n"
    "uniform float u_upper_vertical_angle;\n"
    "uniform float u_lower_vertical_angle;\n"
    "#define DXR_EQ2_SAMPLE(uv) texture(u_texture, uv)\n";

//! LAYERED (arraySize>1) variant: sampler2DArray plus the slice, the GLSL twin
//! of the HLSL's `DXR_LAYERED` branch. Selected per-draw off the SWAPCHAIN's
//! target, exactly as FS_QUAD_ARRAY is (#1601).
static const char *FS_EQUIRECT2_ARRAY_PREAMBLE =
    "#version 330 core\n"
    "in vec3 v_camera_position;\n"
    "in vec3 v_camera_ray;\n"
    "out vec4 fragColor;\n"
    "uniform sampler2DArray u_texture;\n"
    "uniform float u_layer;\n"
    "uniform vec4 u_post_transform;\n"
    "uniform vec4 u_color_scale;\n"
    "uniform vec4 u_color_bias;\n"
    "uniform float u_radius;\n"
    "uniform float u_central_horizontal_angle;\n"
    "uniform float u_upper_vertical_angle;\n"
    "uniform float u_lower_vertical_angle;\n"
    "#define DXR_EQ2_SAMPLE(uv) texture(u_texture, vec3(uv, u_layer))\n";

//! Fragment shader: masked 2D-over-3D composite (#439 Phase 3 GL leg), by
//! u_composite_mode:
//! 0 (LERP): final = M*weave + (1-M)*twod (explicit authored mask).
//! 1 (ALPHA_OVER, #491): final = twod + (1-twod.a)*weave — premultiplied
//!   "over" of the 2D atop the weave, so translucent 2D reveals the 3D scene
//!   (the IMPLICIT Local2D mask; mask unused).
//! 2 (ZONES, ADR-027/#801): final = twod + (1-twod.a)*(M*weave) — M gates
//!   only the WEAVE by zone geometry (binary zone raster, or the #803 opt-in
//!   feather ramp); the 2D composites on top by its own premultiplied alpha.
//! All three sources are window-resolution textures in the same GL
//! framebuffer orientation, 1:1.
static const char *FS_MASKED_COMPOSITE =
    "#version 330 core\n"
    "in vec2 v_uv;\n"
    "out vec4 fragColor;\n"
    "uniform sampler2D u_twod;\n"
    "uniform sampler2D u_mask;\n"
    "uniform sampler2D u_weave;\n"
    "uniform int u_composite_mode;\n"
    "void main() {\n"
    "    vec4 twod  = texture(u_twod,  v_uv);\n"
    "    vec4 weave = texture(u_weave, v_uv);\n"
    "    if (u_composite_mode == 1) {\n"
    "        fragColor = twod + (1.0 - twod.a) * weave;\n"
    "        return;\n"
    "    }\n"
    "    float M = clamp(texture(u_mask, v_uv).r, 0.0, 1.0);\n"
    "    if (u_composite_mode == 2) {\n"
    "        fragColor = twod + (1.0 - twod.a) * (M * weave);\n"
    "        return;\n"
    "    }\n"
    "    fragColor = M * weave + (1.0 - M) * twod;\n"
    "}\n";

/*
 *
 * GL compositor structure
 *
 */

// #439 Phase 3 — authored zone mask (XR_DXR_local_3d_zone), GL R8 texture.
// In-process handle apps author it on the same GL context the composite
// samples from, frame-serialized, so a single texture (no staged copy) is
// coherent. Tier-3 acquire_rt is unimplemented on GL.
struct comp_gl_zone_mask
{
	GLuint tex;  //!< R8 mask, M in [0,1] (1 = 3D / keep weave).
	GLuint fbo;  //!< Framebuffer over tex for the Tier-1/2 scissored clears.
	uint32_t w, h;
	bool submitted; //!< True once submitted at least once (else invisible).
};

struct comp_gl_compositor
{
	//! Must be first — implements xrt_compositor_native.
	struct xrt_compositor_native base;

	// --- GL resources ---
	GLuint program_blit;      //!< Shader for blitting eye to atlas texture
	GLuint program_blit_array; //!< Blit shader for LAYERED (array) swapchains (sampler2DArray)
	GLuint program_window_space; //!< Window-space layer (positioned quad)

	/*!
	 * XR_DXR_cursor_depth v5, the runtime draws the cursor (ADR-046
	 * Amendment 2 B).
	 *
	 * ZERO COST UNLESS REQUESTED: all zero for a session that never chained
	 * XrCursorDepthDrawInfoDXR. layer_commit tests `req.requested` and does
	 * nothing else; the program and the default-look texture are built on
	 * the first real request only.
	 */
	struct
	{
		//! One-frame request from the state tracker, consumed by the next commit.
		struct u_cursor_draw_request req;
		//! This commit carries a cursor (read by gl_frame_takes_fast_path).
		bool pending;
		//! ...and its source is display-referred (an sRGB sprite or the
		//! default look), so a fast-path frame may draw it undecoded.
		bool pending_source_srgb;
		GLuint program;
		bool program_failed;
		GLint loc_corners;
		GLint loc_tex;
		//! ADR-046 Amendment 2 B.7: the crosstalk-softening program, built
		//! on the first frame that softens (never for an on-glass cursor).
		GLuint program_soft;
		bool program_soft_failed;
		GLint loc_soft_corners;
		GLint loc_soft_tex;
		GLint loc_soft_params;
		//! The default look's sprite (premultiplied, sRGB-encoded bytes).
		GLuint default_tex;
		uint64_t default_gen;
		bool default_uploaded;
		//! The shared default look (mirrored OS cursor, else the arrow).
		struct comp_cursor_look look;
		bool announced;
		bool warned_array;
	} cursor_draw;

	/*!
	 * XR_DXR_cursor_depth v7, measured disparity (ADR-046 Amendment 3).
	 *
	 * ZERO COST UNLESS REQUESTED: all zero for a session that never chained
	 * the measured-disparity source. layer_commit tests `req.requested` and
	 * `in_flight` and does nothing else; the read FBO, pixel-pack buffers and
	 * fences are created on the first real request only.
	 */
	struct
	{
		//! One-frame request from the state tracker, consumed by the next commit.
		struct u_cursor_measure_request req;
		GLuint fbo;
		GLuint pbo[3];
		GLsizeiptr pbo_size[3];
		GLsync fence[3];
		struct
		{
			struct u_cursor_measure_request req;
			struct u_cursor_measure_plan plan;
			uint32_t pitch;      //!< bytes per row of each view's copy (RGBA8)
			uint32_t view_bytes; //!< offset of view B's copy
		} meta[3];
		uint32_t next_slot;
		uint32_t in_flight;
		bool announced;
		struct u_cursor_measure_cache cache;
		//! Newest finished measurement; guarded by `cursor_measure_mutex`.
		struct u_cursor_measure_result result;
		uint32_t stat_n, stat_reused;
		uint64_t stat_cpu_ns, stat_cpu_max_ns;
	} cursor_measure;
	//! Guards cursor_measure.result (a leaf lock: the locate may run on another thread).
	struct os_mutex cursor_measure_mutex;
	//! #1581 XrCompositionLayerQuad — world-placed quad through the per-view
	//! camera. Straight vs premultiplied alpha is blend STATE in GL, so one
	//! program covers both; the `_array` twin only exists for arraySize>1
	//! swapchains (sampler2DArray), like program_blit_array.
	GLuint program_quad;
	GLuint program_quad_array;
	//! #1602 XR_KHR_composition_layer_equirect2 — a fullscreen ray-march
	//! through the same per-view camera. Like the quad pair, blending is STATE
	//! so one program covers every blend mode; the `_array` twin exists only
	//! for arraySize>1 swapchains (sampler2DArray).
	GLuint program_equirect2;
	GLuint program_equirect2_array;
	GLuint vao_empty;         //!< Empty VAO for vertex-shader-generated fullscreen quad
	GLuint fbo;               //!< Framebuffer for rendering into atlas texture
	GLuint atlas_texture;    //!< Atlas texture (tile_columns * view_width x tile_rows * view_height)
	uint32_t atlas_tex_width;  //!< Atlas texture width (fixed at init)
	uint32_t atlas_tex_height; //!< Atlas texture height (fixed at init)

	/*!
	 * @name #1589/#1610 — the private compose target
	 *
	 * The atlas is GL_RGBA8 and the display processor is told it holds
	 * ENCODED bytes. A frame that owes an encode (a scene-linear UNORM
	 * source) or a blend (two or more layers) therefore cannot paint it
	 * directly: it paints @ref compose_texture, a GL_SRGB8_ALPHA8 twin of the
	 * atlas, with GL_FRAMEBUFFER_SRGB on — so the fixed-function blender
	 * works in LINEAR and the sRGB OETF is applied exactly once, on write, by
	 * the hardware — and the result is then COPIED verbatim into the atlas.
	 *
	 * `compose_active` false ⟹ the #1589 fast path: every draw goes to the
	 * atlas through the non-decoding binds, byte-identically to the
	 * pre-#1589 renderer.
	 * @{
	 */
	GLuint compose_texture;     //!< GL_SRGB8_ALPHA8 twin of the atlas, or 0.
	uint32_t compose_width;     //!< Its width — always the atlas's.
	uint32_t compose_height;    //!< Its height — always the atlas's.
	bool compose_active;        //!< Is THIS frame composing? Resolved once per layer_commit.
	bool legacy_color;          //!< @ref u_color_legacy_unorm_encoded, cached at init.
	/*! @} */

	/*!
	 * @name Capture source — what the DP will actually receive this frame (#1628)
	 *
	 * On an ordinary frame this is @ref atlas_texture. On a ZERO-COPY frame the
	 * renderer atlas is never painted and the DP is handed the app's own
	 * swapchain texture instead, so a capture that reads @ref atlas_texture
	 * shows the previous frame or nothing at all — which is exactly why the one
	 * path whose tile placement could be wrong was also the one path nobody
	 * could photograph. Mirrors `vk_native`'s `capture_src_image_u64`.
	 *
	 * Re-resolved once per `layer_commit`, before any capture site runs.
	 * @{
	 */
	GLuint capture_src_texture;  //!< Texture the DP consumes this frame.
	uint32_t capture_src_width;  //!< Its width in pixels.
	uint32_t capture_src_height; //!< Its height in pixels.
	/*! @} */

	uint32_t view_width;
	uint32_t view_height;
	uint32_t tile_columns;    //!< Tile columns in atlas layout (default 2 for stereo)
	uint32_t tile_rows;       //!< Tile rows in atlas layout (default 1 for stereo)

	// --- Layer accumulation ---
	struct comp_layer_accum layer_accum;

	/*!
	 * #868 / #875: serialises the frame path against the repaint replay.
	 *
	 * GL needs this for a reason the other backends do not have: a WGL context
	 * can be current on at most ONE thread at a time. The frame path makes
	 * c->hglrc current and releases it before returning, so between app frames
	 * the context is current nowhere — that gap is where a repaint claims it.
	 * The lock is what guarantees the two never overlap.
	 */
	struct os_mutex mutex;

	//! #3177: the window-derived view size was capped to the atlas once (log once).
	bool view_cap_clamp_warned;

	//! #868: the repaint loop. See gl_repaint_thread.
	//! os_* primitives, not std::, because this struct is U_TYPED_CALLOC'd —
	//! calloc runs no constructors, so a std::mutex/std::thread member here
	//! would be undefined behaviour.
	struct os_thread_helper repaint_thread;

	/*!
	 * #868: what the repaint thread needs to replay the last app frame's weave
	 * WITHOUT re-reading app-owned state. Published by layer_commit; see the
	 * #875 deposit half in gl_composite_local_2d.
	 */
	struct
	{
		int enabled;                 //!< DXR_WEAVE_REPAINT=0 disables.
		int force;                   //!< DXR_WEAVE_REPAINT_FORCE=1 correctness probe.
		bool armed;                  //!< False on zero-copy: the atlas IS the app's texture.
		bool app_frame_in_progress;  //!< Set by layer_begin, cleared by layer_commit.
		uint64_t last_app_frame_ns;  //!< Quiet-gate key. Never touched by a repaint.
		struct u_repaint_gate gate;  //!< #1257 interval-aware quiet gate.
		struct u_app_partition partition; //!< #1257 slot partition: xrWaitFrame throttle state.

		//! The 2D-under backdrop the last app frame DEPOSITED. Reused, never
		//! re-flattened — the flatten samples the app's Local2D textures.
		GLuint backdrop_tex;
		uint32_t backdrop_w, backdrop_h;

		//! The atlas + geometry the last app frame wove from (compositor-owned).
		GLuint atlas_tex;
		uint32_t present_w, present_h;
		float last_dt;
		//! #1883: the per-segment partition @ref atlas_tex was painted with
		//! (count 0 = unrouted) — the segment crop reads it, on the app frame
		//! and on every repaint of it.
		struct comp_segments_content seg_content;

		uint64_t count, ticks;       //!< Diagnostics.
	} repaint;

	// --- Platform context ---
#ifdef XRT_OS_WINDOWS
	HWND hwnd;
	HDC hdc;
	HGLRC hglrc;        //!< Compositor's own GL context
	HGLRC app_hglrc;    //!< App's GL context (shared textures)
	HDC app_hdc;        //!< App's device context (for restoring after compositor work)
	struct comp_d3d11_window *own_window; //!< Self-owned window (hosted mode)
	bool owns_window;
#elif defined(XRT_OS_ANDROID)
	void *egl_display;   //!< EGLDisplay
	void *egl_context;   //!< EGLContext
	void *egl_surface;   //!< EGLSurface
#elif defined(__APPLE__)
	struct comp_gl_window_macos *macos_window;  //!< macOS window helper
	bool owns_window;
	bool has_shared_iosurface;
	GLuint iosurface_gl_texture;    //!< GL texture backed by shared IOSurface
	//! Dedicated FBO with iosurface_gl_texture attached. MUST be distinct from
	//! c->fbo: the DP crop helpers temporarily rebind c->fbo's attachment to the
	//! atlas texture, so reusing c->fbo as the present target would clobber where
	//! the weave/composite lands (also required so gl_composite_local_2d can lerp
	//! into the IOSurface target while its internal crop uses c->fbo). Windows
	//! parity: shared_present_fbo.
	GLuint iosurface_present_fbo;
	uint32_t iosurface_width;
	uint32_t iosurface_height;
#endif

	// --- Shared texture (D3D11 interop via WGL_NV_DX_interop2, Windows only) ---
#ifdef XRT_OS_WINDOWS
	bool has_shared_texture;
	ID3D11Device *dx_device;
	ID3D11DeviceContext *dx_context;
	ID3D11Texture2D *dx_shared_texture;
	//! CPU staging for the GL→D3D readback bridge (see gl_shared_readback_upload).
	//! The shared-texture present path weaves into a plain GL render texture, then
	//! glReadPixels the woven region and UpdateSubresource it into the app's
	//! shared D3D texture — the WGL_NV_DX_interop2 write-BACK into the shared
	//! surface is unreliable on this stack. Grown on demand, freed at destroy.
	uint8_t *shared_readback_cpu;
	size_t shared_readback_cap;
	GLuint shared_gl_texture;      //!< Plain GL render texture for the shared-texture weave
	//! Dedicated FBO with shared_gl_texture attached. MUST be distinct from
	//! c->fbo: the DP crop helpers temporarily rebind c->fbo's attachment to the
	//! atlas texture, so reusing c->fbo as the present target would clobber where
	//! the weave/composite lands (and is also required so gl_composite_local_2d
	//! can lerp into the shared target while its internal crop uses c->fbo).
	GLuint shared_present_fbo;
	uint32_t shared_width;
	uint32_t shared_height;

	/*!
	 * ADR-060 texture target binding (XR_DXR_win32_window_binding v9, #2721 —
	 * the GL twin of comp_d3d12_compositor::tt): the reference window + rect
	 * the app draws the shared texture at. TWO slots under `mutex` (frame:
	 * xrEndFrame, read by the weave / canvas / zone anchor / state reply;
	 * locate: xrLocateViews, read only by the window metrics). Only taken
	 * with a windowHandle: this tier needs the window for its WGL device
	 * context, so the window stays the fallback anchor and the GL context's
	 * home; the binding moves the canvas, the metrics and (windowless) the
	 * phase to the target. The reference window is only read.
	 */
	struct
	{
		struct os_mutex mutex;
		struct comp_texture_target frame;
		struct comp_texture_target locate;
		bool locate_valid;
		bool windowless;
		bool anchor_fallback;
		//! The session screen's DP registry entry (system-owned): the windowless DP source.
		const struct xrt_dp_registry_entry *entry;
		//! The windowless primary DP's screen origin, desktop device px.
		int32_t panel_left;
		int32_t panel_top;
		bool clamp_warned;
		bool origin_logged;
		bool anchor_offset_warned;
		bool gl_y_warned;
		int32_t origin_x;
		int32_t origin_y;
		//! Windowless path: the target is wholly on another screen since
		//! this time (0 = it is not), for the lens wish's 0.5 s dwell.
		uint64_t off_panel_since_ns;
		//! The last coverage logged (cov + 1).
		int coverage_logged;
		//! What the last woven bound frame used (under `mutex`).
		struct comp_texture_target_state state;
		//! #2725: phase-snaps user drags of the reference window while the
		//! windowless DP weaves the target (NULL: not armed — anchor fallback,
		//! or a DP without the snap_window_rect slot).
		struct comp_tt_drag_snap *drag_snap;
	} tt;

	// WGL_NV_DX_interop2 function pointers (used by the DComp transit path)
	PFN_wglDXOpenDeviceNV pfn_wglDXOpenDeviceNV;
	PFN_wglDXCloseDeviceNV pfn_wglDXCloseDeviceNV;
	PFN_wglDXRegisterObjectNV pfn_wglDXRegisterObjectNV;
	PFN_wglDXUnregisterObjectNV pfn_wglDXUnregisterObjectNV;
	PFN_wglDXLockObjectsNV pfn_wglDXLockObjectsNV;
	PFN_wglDXUnlockObjectsNV pfn_wglDXUnlockObjectsNV;
#endif

	// --- Display processor ---
	struct xrt_display_processor_gl *display_processor;
	/*!
	 * Multi-screen M6 (ADR-047 Amendment 2): guards @ref display_processor
	 * against the app thread's entry points (eye positions, display mode,
	 * eye-tracking mode) while the weave swaps it for a windowless one when
	 * another screen takes the window handle. The weave thread's own reads
	 * need no lock: the swap happens on that thread.
	 */
	struct os_mutex dp_swap_mutex;
	/*!
	 * N6 Part 1 (#2144): every eye answer this compositor gets from its DP
	 * (the post-process_atlas cache, the HUD, xrLocateViews) is pushed here.
	 * It is read (at the target, clamped — never
	 * extrapolated) only when the DP's own target-time slot fails; a DP
	 * without the slot keeps its "latest" answer unchanged.
	 */
	struct u_eye_history eye_hist;
	//! The session's eye-tracking mode, re-sent to a swapped-in primary DP.
	bool eye_tracking_mode_set;
	uint32_t eye_tracking_mode;
	GLuint dp_crop_fbo;            //!< FBO for cropping atlas to content dims before DP
	GLuint dp_input_texture;       //!< Intermediate texture at content dims for DP input
	uint32_t dp_input_width;       //!< Current dp_input_texture width (0 = not allocated)
	uint32_t dp_input_height;      //!< Current dp_input_texture height

	// --- Eye tracking cache ---
	//! Cached eye positions from layer_commit (where SR weaver has fresh data).
	//! Returned by get_predicted_eye_positions for xrLocateViews (called before layer_commit).
	struct xrt_eye_positions cached_eye_pos;
	bool have_cached_eye_pos;

	// --- State ---
	bool hardware_display_3d;  //!< True when in 3D mode, false = 2D passthrough

	//! Per-frame effective CONTENT layout (#542): the atlas grid actually
	//! painted and handed to the DP this frame — submission-derived,
	//! decoupled from hardware_display_3d (which only drives the DP weave,
	//! HUD, and V-key paths). c->tile_columns/view_width stay the MODE
	//! layout. eff_views == 0 until the first layer commit computes it.
	uint32_t eff_views;
	uint32_t eff_cols;
	uint32_t eff_rows;
	uint32_t eff_tile_w;
	uint32_t eff_tile_h;

	uint64_t last_frame_ns;
	struct u_hud *hud;          //!< HUD overlay (shared u_hud system)
	GLuint hud_texture;         //!< GL texture for HUD pixel upload
	float smoothed_frame_time_ms; //!< Smoothed frame time for HUD FPS display
	struct xrt_device *xdev;
	struct xrt_system_devices *xsysd;
	bool sys_info_set;
	struct xrt_system_compositor_info sys_info;
	bool legacy_app_tile_scaling;      //!< True if app is legacy (gates 0/1 key mode selection)

	//! #1499 / ADR-065: the most views this session can fill, for the V / 0 / 1 key
	//! paths (comp_*_compositor_set_mode_fill_views); 0 = no limit.
	uint32_t mode_fill_views;

	// --- #439 Phase 3 — Local2D / zone-mask consumer (full net-new GL leg) ---
	//! Active authored zone mask (XR_DXR_local_3d_zone). Set by zone_mask_submit
	//! (sticky, last-submit-wins), cleared on that mask's destroy. NOT owned.
	struct comp_gl_zone_mask *active_zone_mask;
	//! True if this frame's accumulator carried any XRT_LAYER_LOCAL_2D layer
	//! (set once at the top of layer_commit). Drives the effective-canvas
	//! supersede + the composite's have_local_2d branch.
	bool local_2d_last_frame;
	//! XR_DXR_display_zones (ADR-027): true when the current frame's
	//! accumulator carries XRT_LAYER_ZONE_3D layers (a "zones frame"). In a
	//! zones frame the canvas output rect, the sticky submitted mask, and
	//! the implicit-mask-from-Local2D rule are all inert; the effective
	//! canvas is the full client window; the wish drives the DP publish
	//! ONLY — the post-weave composite gates the weave by the BINARY zone
	//! raster (or the #803 opt-in feather raster), never by an explicit
	//! wish (#801: the wish is hardware-only). Set in the same per-frame
	//! scan as local_2d_last_frame.
	bool zones_frame;
	//! Explicit per-frame wish (XrDisplayZonesFrameEndInfoDXR.wishMask) set
	//! via comp_gl_compositor_zones_set_frame_wish before commit; NULL =
	//! auto-derive from the zone rects. Not owned — zone_mask_destroy
	//! clears any dangling reference.
	struct comp_gl_zone_mask *frame_wish;
	//! Tier-1 fallback edge state: request_display_mode(true) fired once
	//! on the zones rising edge; never forces 2D on the falling edge.
	//! P4: only taken for legacy DPs (caps.supported == 0) — a zone-capable
	//! DP gets the per-frame wish publish instead (gl_sync_zone_mask_to_dp).
	bool zones_mode_requested;
	//! #224 / ADR-027 hardware-DP zone leg (P4): cached get_local_zone_caps
	//! result. 0 = not queried yet, 1 = supported, 2 = legacy DP.
	int zone_dp_state;
	//! DP zone caps when zone_dp_state == 1.
	struct xrt_dp_local_zone_caps zone_dp_caps;
	//! Published-content generation: bumped on zone_mask_submit, on an
	//! auto-wish re-raster whose rect set / dims actually changed, and on
	//! an explicit-frame-wish source change — NOT per frame.
	uint64_t zone_publish_seq;
	//! True while this client's mask is published to the DP — drives the
	//! clear-on-deactivate edge.
	bool zone_published;
	//! This frame's resolved wish texture + dims, set by
	//! gl_composite_local_2d in zones frames (the explicit frame-wish
	//! authoring texture — same-context, no staging, matching the GL
	//! zone_mask_submit contract — or the auto raster) and reset at the top
	//! of layer_commit. The publish runs same-context after the composite,
	//! so GL command ordering makes the content visible to the DP's calls.
	GLuint zone_publish_tex;
	uint32_t zone_publish_w, zone_publish_h;
	//! Seq-bump caches: last explicit wish pointer actually published, and
	//! the auto raster's rect set (dims via zone_publish_w/h persisting).
	struct comp_gl_zone_mask *zone_frame_wish_last;
	struct xrt_rect zone_wish_rects[XRT_MAX_LAYERS];
	uint32_t zone_wish_rect_count;
	//! Masked-composite program (FS_MASKED_COMPOSITE + VS_FULLSCREEN_QUAD).
	GLuint program_masked_composite;
	//! Post-weave composite scratch. weave_tex receives the DP weave (the DP
	//! is redirected to it when the consumer is active); local2d_scratch holds
	//! the flattened Local2D layers; implicit_mask is the R8 mask rasterized
	//! from the layer rects. Each has its own FBO. Lazily (re)allocated at the
	//! window region dims; the composite lerps them into the window.
	GLuint weave_tex, weave_fbo;
	GLuint local2d_scratch_tex, local2d_scratch_fbo;
	GLuint implicit_mask_tex, implicit_mask_fbo;
	uint32_t composite_scratch_w, composite_scratch_h; // weave + local2d dims
	//! Zones COMPOSITE mask with per-zone opt-in feather
	//! (XrDisplayZoneFeatherDXR, #800/#803). Allocated only when a frame's
	//! zones request feather — the published wish must stay binary (the
	//! implicit_mask raster above), so a feathered composite needs its own
	//! texture. All-hard frames sample the binary raster for the composite.
	//! Re-rastered every feathered zones frame (VK-style).
	GLuint feather_mask_tex, feather_mask_fbo;
	uint32_t feather_mask_w, feather_mask_h;
	//! #491 part 3 — the flattened 2D-UNDER backdrop (Local2D layers before the
	//! projection in list order), handed to the DP via set_background_2d so it
	//! composites `backdrop over captured-desktop` under the 3D weave. Own FBO.
	GLuint backdrop_scratch_tex, backdrop_scratch_fbo;
	uint32_t backdrop_scratch_w, backdrop_scratch_h;
	//! #1795 / ADR-044 §7 — the private GL_SRGB8_ALPHA8 flatten target both
	//! Local2D flattens (over and 2D-under) draw into, with
	//! GL_FRAMEBUFFER_SRGB on, so overlapping layers blend in LINEAR and are
	//! encoded once on write; the result is then COPIED verbatim into
	//! local2d_scratch / backdrop_scratch, which stay GL_RGBA8 holding ENCODED
	//! bytes for every reader. The Local2D twin of compose_texture. 0 under the
	//! legacy hatch or when the stack cannot copy (then the flatten writes the
	//! scratch directly, as before #1795). `local2d_linear_broken` latches a
	//! target that would not come out framebuffer-complete.
	GLuint local2d_linear_tex, local2d_linear_fbo;
	uint32_t local2d_linear_w, local2d_linear_h;
	bool local2d_linear_broken;
	uint32_t implicit_mask_w, implicit_mask_h;
	uint32_t implicit_rect_count;
	struct xrt_rect implicit_rects[XRT_MAX_LAYERS];

	//! MCP capture_frame request box (serviced at end of layer_commit).
	struct mcp_capture_request mcp_capture;

	//! Per-frame capture intent. See u_capture_intent.h.
	struct u_capture_intent capture_intent;

	// --- Transparent-background opt-in plumbing ---
	bool transparent_background;

	// --- Transparent-background present path (Windows: DComp + WGL_NV_DX_interop2) ---
	// See the big comment block above gl_setup_dcomp_present() for the architecture
	// and why it composes two independently-proven halves instead of the reverted
	// (PR #3b) direct-interop-into-flip-model-backbuffer approach.
#ifdef XRT_OS_WINDOWS
	bool dcomp_active;                  //!< True once the DComp present path is wired up.
	ID3D11Device *dcomp_dx_device;      //!< Dedicated D3D11 device for the present bridge.
	ID3D11DeviceContext *dcomp_dx_context;
	IDXGISwapChain1 *dcomp_swapchain;   //!< Flip-model composition swapchain (PREMULTIPLIED).
	IDCompositionDevice *dcomp_device;
	IDCompositionTarget *dcomp_target;
	IDCompositionVisual *dcomp_visual;
	HANDLE dcomp_dx_interop_device;     //!< wglDXOpenDeviceNV(dcomp_dx_device).
	// Off-screen transit texture: GL weaves into it (proven interop path), then a
	// D3D11 fullscreen-quad blit copies it to the swapchain back buffer (RTV write).
	ID3D11Texture2D *dcomp_transit_tex;
	ID3D11ShaderResourceView *dcomp_transit_srv;
	GLuint dcomp_transit_gl_tex;        //!< GL view of dcomp_transit_tex.
	GLuint dcomp_transit_fbo;           //!< FBO bound to dcomp_transit_gl_tex.
	HANDLE dcomp_transit_iop;           //!< wglDXRegisterObjectNV handle for the transit tex.
	// D3D11 fullscreen-triangle blit pipeline.
	ID3D11VertexShader *dcomp_vs;
	ID3D11PixelShader *dcomp_ps;
	ID3D11SamplerState *dcomp_samp;
	uint32_t dcomp_present_w, dcomp_present_h;

	// P0.3 (#573) — no-interop readback fallback. When WGL_NV_DX_interop2 is
	// unavailable (near-extinct hardware), GL can't share a texture with D3D11, so
	// the weave goes to the default framebuffer (the opaque path) and per frame we
	// glReadPixels it → upload to this DYNAMIC (CPU-write) D3D11 texture → reuse the
	// same blit + DComp Present. Lets chroma-key be deleted everywhere. Shares the
	// dcomp_dx_device/swapchain/target/blit pipeline with the interop path above.
	bool dcomp_readback_active;          //!< True once the readback present path is wired up.
	// Dedicated RGBA GL weave target — NOT FBO 0. The window's default framebuffer
	// has no usable alpha (glReadPixels returns A=1), which would turn the α=0
	// see-through holes into opaque black; weaving into a real RGBA texture
	// preserves the premultiplied alpha the DComp present needs.
	GLuint dcomp_readback_gl_tex;        //!< RGBA8 GL texture the DP weaves into.
	GLuint dcomp_readback_gl_fbo;        //!< FBO around dcomp_readback_gl_tex.
	ID3D11Texture2D *dcomp_readback_tex; //!< DYNAMIC RGBA source uploaded each frame.
	ID3D11ShaderResourceView *dcomp_readback_srv;
	uint8_t *dcomp_readback_cpu;         //!< glReadPixels CPU target (w*h*4 bytes).

	// --- Interop-device adapter placement (ADR-037 §5, #1159) ---
	//! Panel origin in OS virtual-screen coordinates, kept so the ADR-037 §2
	//! resolver can be called from anywhere in this file. Only
	//! `DXR_D3D_FORCE_GPU=scanout` actually reads it.
	int32_t panel_screen_left, panel_screen_top;
	//! LUID of the adapter the compositor's GL context runs on, when the driver
	//! reports one. See gl_query_context_luid().
	LUID gl_context_luid;
	bool gl_context_luid_valid;

	/*!
	 * @name Multi-screen M6 + M3 (ADR-047 D2/D3, OpenGL)
	 *
	 * The segment manager is (re)built on the weave thread, with the GL
	 * context current, the first weave after comp_gl_compositor_set_screens.
	 * @ref seg_pub_mutex guards the manager pointer (the app thread asks it
	 * for segment eyes), the published table and the routing.
	 * @{
	 */
	struct comp_gl_segments *segments;
	struct xrt_screen_list *seg_screens;             //!< heap copy, NULL = not handed over
	struct xrt_system_compositor_info *seg_sys_info; //!< heap copy (the DP registry)
	bool seg_rebuild;                                //!< a new list arrived: rebuild on the next weave
	uint64_t seg_pinned_display_id;
	//! ADR-047 Amendment 8 (#2305): the screen whose DP display_processor is
	//! while the home screen is gone (screen_id 0 = the home's); kept across
	//! rebuilds.
	struct comp_segments_away seg_away;
	//! #2247: the last weave's table does not cover the primary screen (the
	//! window has wholly left it): the session's DP is asked for 2D there,
	//! and gets the session's mode back when the window returns. Written by
	//! the weave, read by comp_gl_compositor_request_display_mode.
	bool seg_primary_uncovered;
	/*!
	 * #2671: the session's 3D window is hidden (minimized, cloaked or every
	 * pixel on the 3D screen covered), latched by @ref visibility's transition
	 * callback under dp_swap_mutex. The GL DP is then asked for 2D whatever
	 * the session's mode; under the hub the hub holds the same latch
	 * (comp_hub_d3d11_set_window_hidden).
	 */
	bool window_hidden;
	//! #2671: the session's own last 2D/3D request — what a hidden window's
	//! return restores (lens-preference-ownership.md). Under dp_swap_mutex.
	bool session_wants_3d;
	//! #2671: the window went hidden; the next zone publish after it is seen
	//! again starts from scratch (clear, then publish). Set by the callback.
	volatile LONG zone_reeval_owed;
	//! #2671: low-rate visibility tracker for the window (NULL = always visible).
	struct u_window_visibility *visibility;
	//! ADR-062 D3 (tier 2): the own legs' skipped-weave ledger (under c->mutex).
	struct u_window_visibility_skip t2;
	struct os_mutex seg_pub_mutex;
	struct xrt_segment_metrics seg_pub;               //!< the table the last weave took (count 0 = one view set)
	struct xrt_segment_view_routing seg_route;        //!< the routing the last locate handed out
	//! Change-only logging of the applied routing.
	struct xrt_segment_view_routing seg_route_logged;
	/*! @} */
#endif

#ifdef __APPLE__
	/*!
	 * #2671 (macOS): the bound or own NSView's window is hidden (minimized,
	 * on another Space, its app hidden, or fully covered), latched by
	 * @ref visibility's transition callback under dp_swap_mutex. The GL DP is
	 * then asked for 2D whatever the session's mode; the frame is still
	 * woven (no tier 2 here, like Metal).
	 */
	bool window_hidden;
	//! #2671: the session's own last 2D/3D request — what a hidden window's
	//! return restores. Under dp_swap_mutex.
	bool session_wants_3d;
	//! #2671: low-rate visibility tracker for the view (NULL = always visible:
	//! a shared-IOSurface texture session, whose app presents).
	struct u_window_visibility *visibility;
#endif

#ifdef XRT_GL_HUB
	/*!
	 * @name #2317 P3: the D3D11 hub (default; DXR_HUB=0 kills)
	 *
	 * While @ref hub.active the GL atlas IS the deposit's texture (zero copies),
	 * painted top-down; the hub weaves it with the D3D11 display processor and
	 * presents it to the app's HWND, and this compositor's own weave, present,
	 * repaint replay, DwmFlush pacing and GL display processor are not used.
	 * @{
	 */
	struct
	{
		bool active;
		//! Stage A1 stood the hub up at create; never cleared. Only such a
		//! session takes c->mutex and dp_swap_mutex in predict_frame (a
		//! refused one never did).
		bool engaged;
		struct comp_hub_d3d11 *split;
		struct comp_gl_deposit *dep;
		//! The GL atlas the native legs paint, swapped back in on a retire.
		GLuint native_atlas;
		//! What a retire needs to stand the GL display processor up.
		void *dp_factory_gl;
		void *dp_window;
		//! The session's last 3D wish, re-sent to a retire's fresh GL DP.
		bool want_3d;
		//! The deposit's adapter came from GL_DEVICE_LUID_EXT (placement `luid=`).
		bool luid_exact;
		//! A retire handed the HWND back to GL's presenter: log the first
		//! SwapBuffers after it, once.
		bool log_first_native_present;
		//! After a retire: the GL DP's factory has not succeeded yet (retried,
		//! frames held). See gl_hub_retry_dp.
		bool dp_owed;
		uint32_t dp_owed_frames;
		uint32_t dp_attempts;
		//! #867: the predicted display time handed out last (monotonic clamp).
		uint64_t last_display_time_ns;
		//! The POST_COMPOSE capture intent handed to the hub this frame.
		struct u_capture_intent capture;
		//! #3118: Stage A's inputs, kept so a re-home (gl_hub_rehome_locked)
		//! asks the hub exactly as the create did.
		void *dp_factory_d3d11;
		int32_t screen_left;
		int32_t screen_top;
	} hub;
	/*! @} */
#endif

	/*!
	 * #2317 P3: this frame paints the atlas TOP-DOWN (D3D row order) because its
	 * target is the hub's D3D11 deposit: `glClipControl(GL_UPPER_LEFT)` flips
	 * every draw within its viewport and @ref gl_atlas_viewport mirrors the
	 * viewport itself about @ref atlas_flip_h (the frame's content height), so
	 * the content box lands at D3D's top-left, upright, view 0 first. Always
	 * false off the hub, where every call below is the unchanged GL call.
	 */
	bool atlas_top_down;
	GLint atlas_flip_h;
};

/*!
 * #2317 P3: glViewport / glScissor for an ATLAS pass. Off the hub this is the
 * plain call; under it the rectangle is mirrored about the content height (see
 * @ref comp_gl_compositor::atlas_top_down).
 */
static inline void
gl_atlas_viewport(const struct comp_gl_compositor *c, GLint x, GLint y, GLsizei w, GLsizei h)
{
	glViewport(x, c->atlas_top_down ? c->atlas_flip_h - y - (GLint)h : y, w, h);
}

static inline void
gl_atlas_scissor(const struct comp_gl_compositor *c, GLint x, GLint y, GLsizei w, GLsizei h)
{
	glScissor(x, c->atlas_top_down ? c->atlas_flip_h - y - (GLint)h : y, w, h);
}

//! #2317 P3: the D3D11 hub has this session (always false on a build without it).
static inline bool
gl_hub_active(const struct comp_gl_compositor *c)
{
#ifdef XRT_GL_HUB
	return c->hub.active;
#else
	(void)c;
	return false;
#endif
}

#ifdef XRT_GL_HUB
/*!
 * #2317 P3: what `DXR_HUB` asks of the GL shim — the D3D11 tier's policy
 * (`d3d11_hub_policy`), read the same way: once, through the settings chain
 * (env > per-user > machine), parsed by the split gate's shared tri-state
 * parser, so both tiers agree on every spelling.
 *
 * - unset / empty: was DEFAULT under #3154; now NOT requested (see @ref gl_hub_allowed). Then: the hub engages for a session that passes
 *   @ref gl_hub_stage_a1's checks, on a cross-adapter box and on one adapter,
 *   as for D3D11 (ADR-059 Amendment 4). GL was opt-in (exactly `=1`) until
 *   this flip.
 * - a false spelling (`0`, `f…`, `n…`, `off`): the KILL SWITCH — the GL
 *   compositor's own legs (`reason=disabled_by_env`).
 * - anything else (`1`): FORCED — today the same engage as the default; it
 *   forces nothing past a refusal.
 */
static enum comp_split_gate_setting_policy
gl_hub_policy(void)
{
	static int policy = -1;
	if (policy < 0) {
		policy = (int)comp_split_gate_setting_policy("DXR_HUB");
	}
	return (enum comp_split_gate_setting_policy)policy;
}

/*!
 * The hub may carry this process's GL sessions: OPT-IN again (`DXR_HUB=1`).
 *
 * The default of #3154 is withdrawn until the resize crash is understood: with
 * the hub up, an app that resizes its window in quick steps dies in its own
 * `glDrawElements` (a read of address 0 in the GL driver), 4 of 4 runs on a
 * cross-adapter box, and never with the GL compositor's own legs. Unset is
 * therefore `reason=not_requested`, as before that change.
 */
static inline bool
gl_hub_allowed(void)
{
	return gl_hub_policy() == COMP_SPLIT_GATE_SETTING_FORCED;
}
#endif


#ifdef XRT_OS_WINDOWS
/*!
 * Make @p rc current on this thread and say whether it IS current (#3177).
 *
 * `wglMakeCurrent` on a window's DC can fail for a moment: measured on the D3D11
 * hub while the window is resized in quick steps, where it returns
 * ERROR_TRANSFORM_NOT_SUPPORTED (2004) and succeeds a few milliseconds later
 * (second try, 5-11 ms, every time in 4 runs). Every switch on the app's thread
 * used to be unchecked, so one such failure at the end of a frame returned to
 * the app with the COMPOSITOR's context current, and the app's next draw call
 * ran against names of another context: a read of address 0 inside the driver.
 *
 * So: retry for a bounded time, and tell the caller. A caller restoring the
 * app's context that still fails must not leave ours current (see
 * @ref gl_restore_caller_context).
 */
#define GL_MAKE_CURRENT_RETRY_NS (250ull * 1000 * 1000)
static bool
gl_make_current_checked(const char *where, HDC hdc, HGLRC rc)
{
	if (wglMakeCurrent(hdc, rc)) {
		return true;
	}
	const DWORD err = GetLastError();
	const uint64_t t0 = os_monotonic_get_ns();
	bool ok = false;
	int tries = 1;
	while (!ok && os_monotonic_get_ns() - t0 < GL_MAKE_CURRENT_RETRY_NS) {
		Sleep(1);
		ok = wglMakeCurrent(hdc, rc) != FALSE;
		tries++;
	}
	static int logged = 0;
	if (logged < 8 || !ok) {
		logged++;
		U_LOG_W("GL context switch at %s failed (err=%lu): %s after %d tries, %.1f ms (#3177; the first 8 and every "
		        "lasting failure are logged)",
		        where, (unsigned long)err, ok ? "succeeded" : "STILL FAILING", tries,
		        (double)(os_monotonic_get_ns() - t0) / 1e6);
	}
	return ok;
}

/*!
 * Give the calling thread back the context it had on entry. If that cannot be
 * done, leave it with NO context: the app's GL calls then do nothing, where
 * with the compositor's context they would act on the wrong objects.
 */
static void
gl_restore_caller_context(const char *where, HDC prev_hdc, HGLRC prev_hglrc)
{
	if (prev_hglrc != NULL && gl_make_current_checked(where, prev_hdc, prev_hglrc)) {
		return;
	}
	wglMakeCurrent(NULL, NULL);
	if (prev_hglrc != NULL) {
		U_LOG_E("GL context at %s: the caller's context could not be restored; the thread is left with none (#3177)",
		        where);
	}
}
#endif

static inline struct comp_gl_compositor *
gl_comp(struct xrt_compositor *xc)
{
	return (struct comp_gl_compositor *)xc;
}

#ifdef XRT_OS_WINDOWS
/*
 *
 * ADR-060 texture target binding helpers (#2721; the GL twins of the
 * d3d12_tt_* helpers in comp_d3d12_compositor.cpp).
 *
 */

static inline bool
gl_tt_bound(const struct comp_gl_compositor *c)
{
	return c->tt.frame.bound; // set at create, immutable after
}

/*!
 * Resolve the named (reference window, rect) NOW, clamped to the shared
 * texture. One computation for phase, metrics and canvas (ADR-060 §2).
 */
static bool
gl_tt_resolve(struct comp_gl_compositor *c,
              bool for_locate,
              struct comp_texture_target_resolved *out,
              struct comp_texture_target *out_named)
{
	out->valid = false;
	if (!gl_tt_bound(c)) {
		return false;
	}
	struct comp_texture_target named;
	os_mutex_lock(&c->tt.mutex);
	named = (for_locate && c->tt.locate_valid) ? c->tt.locate : c->tt.frame;
	os_mutex_unlock(&c->tt.mutex);
	if (out_named != NULL) {
		*out_named = named;
	}
	return comp_texture_target_resolve_win32(&named, c->shared_width, c->shared_height, out);
}

/*!
 * The client region zone / Local2D / mask rects are expressed in, and (when
 * @p out_origin is non-NULL) its origin on the desktop. Under a texture target
 * binding that region IS the target (ADR-060 §3); otherwise the window's
 * client area. False when it cannot be resolved.
 */
static bool
gl_client_geometry(
    struct comp_gl_compositor *c, uint32_t *out_w, uint32_t *out_h, POINT *out_origin, bool for_locate = false)
{
	if (gl_tt_bound(c)) {
		struct comp_texture_target_resolved r;
		if (!gl_tt_resolve(c, for_locate, &r, NULL)) {
			return false;
		}
		*out_w = r.screen.w;
		*out_h = r.screen.h;
		if (out_origin != NULL) {
			out_origin->x = r.screen.x;
			out_origin->y = r.screen.y;
		}
		return true;
	}
	RECT rc;
	if (c->hwnd == NULL || !GetClientRect(c->hwnd, &rc) || rc.right <= 0 || rc.bottom <= 0) {
		return false;
	}
	if (out_origin != NULL) {
		out_origin->x = 0;
		out_origin->y = 0;
		if (!ClientToScreen(c->hwnd, out_origin)) {
			return false;
		}
	}
	*out_w = (uint32_t)rc.right;
	*out_h = (uint32_t)rc.bottom;
	return true;
}

//! Store what a bound frame used — XrWin32TextureTargetStateDXR at the next xrWaitFrame.
static void
gl_tt_store_state(struct comp_gl_compositor *c,
                  uint64_t flags,
                  const struct comp_texture_target_resolved *r,
                  const struct comp_texture_target *woven)
{
	os_mutex_lock(&c->tt.mutex);
	c->tt.state.valid = true;
	c->tt.state.flags = flags;
	c->tt.state.screen_x = r->screen.x;
	c->tt.state.screen_y = r->screen.y;
	c->tt.state.rect_x = woven->x;
	c->tt.state.rect_y = woven->y;
	c->tt.state.rect_w = r->screen.w;
	c->tt.state.rect_h = r->screen.h;
	c->tt.state.display_time_ns = c->layer_accum.data.display_time_ns;
	os_mutex_unlock(&c->tt.mutex);
}

/*!
 * ADR-060 (#2721), windowless path: the lens wish of the DP's screen follows
 * the target the way the segment manager's primary follows a window (#2247):
 * 2D once the target has been wholly on another screen for the hand-off's
 * 0.5 s, back to the session's wish at once. Edges only.
 */
static void
gl_tt_lens_follow(struct comp_gl_compositor *c, enum comp_texture_target_coverage cov)
{
	const uint64_t now = os_monotonic_get_ns();
	if (cov != COMP_TEXTURE_TARGET_COVERAGE_OFF_PANEL) {
		c->tt.off_panel_since_ns = 0;
	} else if (c->tt.off_panel_since_ns == 0) {
		c->tt.off_panel_since_ns = now;
	}
	const bool uncovered =
	    c->tt.off_panel_since_ns != 0 && now - c->tt.off_panel_since_ns >= (uint64_t)U_TIME_1S_IN_NS / 2;
	if (uncovered == c->seg_primary_uncovered) {
		return;
	}
	// The same latch the request_display_mode entry point reads.
	c->seg_primary_uncovered = uncovered;
	if (uncovered) {
		// #3118: the zone wish is withheld from now on; back, it starts from scratch.
		InterlockedExchange(&c->zone_reeval_owed, 1);
	}
	const bool want = c->hardware_display_3d && !uncovered && !c->window_hidden;
	(void)xrt_display_processor_gl_request_display_mode(c->display_processor, want);
	U_LOG_W("ADR-060: the texture target %s the 3D screen%s — its lens wish %s%s (gl, #2721)",
	        uncovered ? "has been off" : "is back on", uncovered ? " for 0.5 s" : "", want ? "3D" : "2D",
	        uncovered ? ", its zone wish withheld (#3118)" : "");
}

/*!
 * ADR-060 (#2721), windowless path: fill the canvas (GL rows 0..h-1 of the
 * bound shared present FBO, the region read back) with ONE view of the atlas
 * — the middle view, the left eye of a stereo pair — linearly scaled, as the
 * segment manager's flat fill does.
 */
static void
gl_tt_flat(struct comp_gl_compositor *c, GLuint atlas_tex, uint32_t w, uint32_t h)
{
	const uint32_t cols = c->eff_cols > 0 ? c->eff_cols : c->tile_columns;
	const uint32_t rows = c->eff_rows > 0 ? c->eff_rows : c->tile_rows;
	const uint32_t tw = c->eff_tile_w > 0 ? c->eff_tile_w : c->view_width;
	const uint32_t th = c->eff_tile_h > 0 ? c->eff_tile_h : c->view_height;
	if (cols == 0 || rows == 0 || tw == 0 || th == 0) {
		return;
	}
	const uint32_t vi = (cols * rows - 1) / 2;
	const struct comp_seg_rect tile = {0, 0, tw, th};
	const struct comp_seg_rect sg = comp_segments_gl_atlas_rect(&tile, vi % cols, vi / cols, rows, tw, th);
	glDisable(GL_SCISSOR_TEST);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, c->fbo);
	glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, atlas_tex, 0);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, c->shared_present_fbo);
	glBlitFramebuffer(sg.x, sg.y, sg.x + (GLint)sg.w, sg.y + (GLint)sg.h, 0, 0, (GLint)w, (GLint)h,
	                  GL_COLOR_BUFFER_BIT, GL_LINEAR);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
	glBindFramebuffer(GL_FRAMEBUFFER, c->shared_present_fbo);
}

/*!
 * ADR-060 (#2721): before a bound frame's weave — resolve the target NOW,
 * phase the windowless DP from it, and say what the frame will report. False
 * when the reference window died since xrEndFrame (the caller weaves at the
 * last good geometry and reports nothing for this frame).
 *
 * The woven region is the target rect at the BOTTOM-LEFT of the panel-sized
 * GL render target, GL convention (rows 0..h-1 read back and uploaded top-down,
 * which the app V-flips) — the same placement this tier's zones frames use.
 * A windowless DP therefore has to take its vertical phase from the present
 * origin alone and its viewport as-is; a DP that converts the GL viewport to
 * a top-left origin with the DISPLAY height (rather than the target's) puts
 * the canvas at y = display_h - h. That is a vendor DP property this compositor
 * cannot see, so it is WARNed once and left to a panel check.
 */
static bool
gl_tt_before_weave(struct comp_gl_compositor *c,
                   struct comp_texture_target_resolved *out_r,
                   struct comp_texture_target *out_named,
                   uint64_t *out_state,
                   bool *out_flat)
{
	*out_state = 0;
	*out_flat = false;
	if (!gl_tt_resolve(c, false, out_r, out_named)) {
		return false;
	}
	if (out_r->clamped) {
		*out_state |= COMP_TEXTURE_TARGET_STATE_CLAMPED;
		if (!c->tt.clamp_warned) {
			c->tt.clamp_warned = true;
			U_LOG_W("ADR-060: target rect larger than the shared texture (%ux%u) — woven clamped to %ux%u",
			        c->shared_width, c->shared_height, out_r->screen.w, out_r->screen.h);
		}
	} else {
		c->tt.clamp_warned = false; // one WARN per clamp episode
	}
	if (c->tt.windowless && c->display_processor != NULL) {
		*out_state |= COMP_TEXTURE_TARGET_STATE_WINDOWLESS_PHASE;
		// This tier weaves a texture session with ONE DP: a target that
		// touches another screen is filled flat (one view) instead of woven
		// at an origin the panel does not cover. Judged every frame.
		const enum comp_texture_target_coverage cov = comp_texture_target_coverage_for_entry(
		    out_r, c->tt.entry, c->seg_screens, c->seg_pinned_display_id);
		gl_tt_lens_follow(c, cov);
		if (c->tt.coverage_logged != (int)cov + 1) {
			c->tt.coverage_logged = (int)cov + 1;
			U_LOG_W("ADR-060: texture target at (%d,%d) %ux%u is %s (gl, #2721)", out_r->screen.x,
			        out_r->screen.y, out_r->screen.w, out_r->screen.h,
			        comp_texture_target_coverage_str(cov));
		}
		if (cov != COMP_TEXTURE_TARGET_COVERAGE_ON_PANEL) {
			// #2725: filled flat, not phased — nothing to snap.
			comp_tt_drag_snap_update(c->tt.drag_snap, out_named->ref, out_named->x, out_named->y, false);
			*out_state |= COMP_TEXTURE_TARGET_STATE_FLAT_SEGMENT;
			*out_flat = true;
			return true;
		}
		int32_t ox = 0, oy = 0;
		comp_texture_target_present_origin(out_r, c->tt.panel_left, c->tt.panel_top, &ox, &oy);
		xrt_display_processor_gl_set_present_origin(c->display_processor, ox, oy);
		// #2725: this frame is phased from the target's origin — drags snap.
		comp_tt_drag_snap_update(c->tt.drag_snap, out_named->ref, out_named->x, out_named->y, true);
		if (!c->tt.origin_logged) {
			c->tt.origin_logged = true;
			U_LOG_W(
			    "ADR-060: windowless texture DP phased from present origin (%d,%d) — target at (%d,%d) "
			    "%ux%u, screen at (%d,%d)",
			    ox, oy, out_r->screen.x, out_r->screen.y, out_r->screen.w, out_r->screen.h,
			    c->tt.panel_left, c->tt.panel_top);
		} else if (ox != c->tt.origin_x || oy != c->tt.origin_y) {
			U_LOG_I("ADR-060: present origin -> (%d,%d)", ox, oy);
		}
		c->tt.origin_x = ox;
		c->tt.origin_y = oy;
		if (!c->tt.gl_y_warned && out_r->screen.h != c->shared_height) {
			c->tt.gl_y_warned = true;
			U_LOG_W(
			    "ADR-060: GL windowless weave of a %ux%u target in a %ux%u render target, canvas at the GL "
			    "bottom-left — correct only for a DP that phases vertically from the present origin and "
			    "takes the GL viewport as-is (not converted with the display height)",
			    out_r->screen.w, out_r->screen.h, c->shared_width, c->shared_height);
		}
	} else if (c->tt.anchor_fallback) {
		*out_state |= COMP_TEXTURE_TARGET_STATE_ANCHOR_FALLBACK;
		POINT anchor;
		if (comp_texture_target_client_origin_win32(c->hwnd, &anchor, NULL)) {
			const bool offset = out_r->screen.x != anchor.x || out_r->screen.y != anchor.y;
			if (offset && !c->tt.anchor_offset_warned) {
				c->tt.anchor_offset_warned = true;
				U_LOG_W(
				    "ADR-060: target at (%d,%d) is not at the windowHandle anchor's client origin "
				    "(%d,%d) — "
				    "the windowed DP phases from the anchor, so the weave phase is off by the target's "
				    "offset (no padded anchor weave on the GL tier)",
				    out_r->screen.x, out_r->screen.y, (int)anchor.x, (int)anchor.y);
			} else if (!offset) {
				c->tt.anchor_offset_warned = false; // one WARN per episode
			}
		}
	}
	return true;
}
#endif // XRT_OS_WINDOWS


#ifdef XRT_OS_WINDOWS
/*
 *
 * Interop-device adapter placement (ADR-037 §5, #1159).
 *
 * This compositor creates D3D11 devices in two places — the transparency
 * (DComp) present bridge and the device that opens the app's shared texture.
 * Both used to pass a NULL adapter to D3D11CreateDevice, i.e. "whatever DXGI
 * hands back first", which is a placement decision made by nobody: on a hybrid
 * box that adapter need not be the one the GL context lives on, and a
 * cross-adapter WGL_NV_DX_interop share is a per-frame copy through the OS.
 *
 * What GL can and cannot have. ADR-037 §5 puts OpenGL in the "OS, advisory" row
 * for a hard reason: there is no GL analogue of `suggested_d3d_luid` or
 * `select_physical_device`, so the runtime CANNOT place the GL context. The
 * driver does, steered only by the per-exe `UserGpuPreferences` pin and the
 * `NvOptimusEnablement` export. So the goal here is the reachable one: put the
 * interop devices on *whatever adapter the GL context already landed on*, and
 * say so in the log — including when we could not tell.
 *
 * How the GL context's adapter is determined, best evidence first:
 *   1. `GL_EXT_memory_object_win32` → `glGetUnsignedBytevEXT(GL_DEVICE_LUID_EXT)`.
 *      This is the driver reporting its own D3D LUID through a Khronos
 *      extension; it is exact, not a guess. Present on current NVIDIA, Intel
 *      and AMD Windows drivers.
 *   2. `GL_VENDOR` → PCI vendor id, matched against the DXGI adapters. Only
 *      trusted when it names exactly one adapter (the common iGPU+dGPU split is
 *      two different vendors, so it usually does). Heuristic.
 *   3. `GL_RENDERER` compared against the DXGI adapter descriptions, to
 *      separate two adapters from the same vendor. Heuristic.
 *   4. No evidence at all → the ADR-037 §2 resolver's answer. Deliberate and
 *      logged as a fallback — still strictly better than NULL, because the
 *      ranking and the `DXR_D3D_FORCE_GPU` override channel both apply.
 *
 */

//! One resolved interop-device adapter, plus the reason it was chosen.
struct gl_interop_adapter
{
	//! AddRef'd, or NULL when nothing could be resolved (caller passes NULL to
	//! D3D11CreateDevice and keeps today's behaviour).
	IDXGIAdapter *adapter;
	LUID luid;
	WCHAR description[128];
	//! Short static string naming the rule that decided. Never NULL.
	const char *provenance;
	//! True only when the GL context's LUID is KNOWN and equals `luid`. False
	//! also means "unknown" — never read it as "known to differ".
	bool confirmed_same_as_gl;
};

/*!
 * The LUID of the adapter the *current* GL context runs on, as reported by the
 * driver via GL_EXT_memory_object_win32. Returns false when the extension is
 * absent or the query errors — that is a legitimate outcome, not a failure.
 */
static bool
gl_query_context_luid(LUID *out_luid)
{
	if (out_luid == NULL) {
		return false;
	}
	if (!GLAD_GL_EXT_memory_object_win32 || glad_glGetUnsignedBytevEXT == NULL) {
		return false;
	}

	// Drain any pre-existing error so the one we check below is ours. Bounded:
	// with no current context glGetError() is not required to ever return
	// GL_NO_ERROR, and this must not become a hang at session create.
	for (int drain = 0; drain < 16 && glGetError() != GL_NO_ERROR; drain++) {
	}

	GLubyte bytes[GL_LUID_SIZE_EXT] = {0};
	glGetUnsignedBytevEXT(GL_DEVICE_LUID_EXT, bytes);
	if (glGetError() != GL_NO_ERROR) {
		return false;
	}

	static_assert(sizeof(LUID) == GL_LUID_SIZE_EXT, "GL_DEVICE_LUID_EXT is not LUID-sized");
	memcpy(out_luid, bytes, sizeof(LUID));
	return true;
}

//! The PCI vendor id GL_VENDOR implies, or 0 when it names no adapter vendor.
static UINT
gl_vendor_id_from_gl_strings(void)
{
	const char *vendor = glGetString != NULL ? (const char *)glGetString(GL_VENDOR) : NULL;
	if (vendor == NULL) {
		return 0;
	}
	if (strstr(vendor, "NVIDIA") != NULL || strstr(vendor, "nvidia") != NULL) {
		return 0x10DE;
	}
	if (strstr(vendor, "Intel") != NULL || strstr(vendor, "INTEL") != NULL) {
		return 0x8086;
	}
	if (strstr(vendor, "AMD") != NULL || strstr(vendor, "ATI") != NULL ||
	    strstr(vendor, "Advanced Micro") != NULL) {
		return 0x1002;
	}
	return 0;
}

//! Case-insensitive "does GL_RENDERER mention this DXGI description?", ignoring
//! the `(R)` / `(TM)` noise DXGI puts in descriptions and GL usually does not.
static bool
gl_renderer_mentions(const WCHAR *dxgi_description)
{
	const char *renderer = glGetString != NULL ? (const char *)glGetString(GL_RENDERER) : NULL;
	if (renderer == NULL || dxgi_description == NULL) {
		return false;
	}

	char needle[128] = {0};
	size_t n = 0;
	for (size_t i = 0; dxgi_description[i] != L'\0' && n + 1 < sizeof(needle); i++) {
		WCHAR wc = dxgi_description[i];
		// Drop the parens and anything non-ASCII (the (R) / (TM) marks DXGI
		// carries and GL_RENDERER usually does not).
		if (wc == L'(' || wc == L')' || wc > 0x7F) {
			continue;
		}
		if (wc == L'R' && i > 0 && dxgi_description[i - 1] == L'(') {
			continue;
		}
		needle[n++] = (char)tolower((unsigned char)wc);
	}
	if (n == 0) {
		return false;
	}

	char hay[512] = {0};
	size_t h = 0;
	for (size_t i = 0; renderer[i] != '\0' && h + 1 < sizeof(hay); i++) {
		char ch = renderer[i];
		if (ch == '(' || ch == ')') {
			continue;
		}
		if (ch == 'R' && i > 0 && renderer[i - 1] == '(') {
			continue;
		}
		hay[h++] = (char)tolower((unsigned char)ch);
	}

	// Both sides normalise to "intel uhd graphics 770" / "nvidia geforce rtx
	// 3080", so a plain substring test is enough — GL_RENDERER's extra tail
	// ("/PCIe/SSE2") does not defeat it.
	return strstr(hay, needle) != NULL;
}

/*!
 * Resolve the adapter one of this compositor's D3D11 interop devices should be
 * created on. @p purpose names the device in the log ("transparency present
 * bridge", "shared-texture upload"). Never returns an adapter the caller must
 * use: a NULL `adapter` means "no better answer than DXGI's default".
 */
static struct gl_interop_adapter
gl_resolve_interop_adapter(struct comp_gl_compositor *c, const char *purpose)
{
	struct gl_interop_adapter out = {};
	out.provenance = "unresolved";

	IDXGIFactory1 *factory = NULL;
	if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory)) || factory == NULL) {
		U_LOG_W(
		    "ADR-037 §5 GL interop device (%s): no DXGI factory — falling back to the DXGI "
		    "default adapter (#1159)",
		    purpose);
		return out;
	}

	// Pass 1 — the driver's own answer. Exact when it is available.
	if (c->gl_context_luid_valid) {
		IDXGIAdapter1 *a = NULL;
		for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
			DXGI_ADAPTER_DESC1 d = {};
			if (SUCCEEDED(a->GetDesc1(&d)) && d.AdapterLuid.HighPart == c->gl_context_luid.HighPart &&
			    d.AdapterLuid.LowPart == c->gl_context_luid.LowPart) {
				out.adapter = a; // keep the reference
				out.luid = d.AdapterLuid;
				wcsncpy_s(out.description, d.Description, _TRUNCATE);
				out.provenance = "GL context LUID (GL_EXT_memory_object_win32)";
				out.confirmed_same_as_gl = true;
				factory->Release();
				return out;
			}
			a->Release();
		}
	}

	// Pass 2/3 — vendor id, then the renderer string to split a vendor tie.
	const UINT want_vendor = gl_vendor_id_from_gl_strings();
	if (want_vendor != 0) {
		IDXGIAdapter1 *vendor_hit = NULL;
		DXGI_ADAPTER_DESC1 vendor_desc = {};
		int vendor_count = 0;
		IDXGIAdapter1 *renderer_hit = NULL;
		DXGI_ADAPTER_DESC1 renderer_desc = {};
		int renderer_count = 0;

		IDXGIAdapter1 *a = NULL;
		for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
			DXGI_ADAPTER_DESC1 d = {};
			if (FAILED(a->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0 ||
			    d.VendorId != want_vendor) {
				a->Release();
				continue;
			}
			vendor_count++;
			if (vendor_hit == NULL) {
				a->AddRef();
				vendor_hit = a;
				vendor_desc = d;
			}
			if (gl_renderer_mentions(d.Description)) {
				renderer_count++;
				if (renderer_hit == NULL) {
					a->AddRef();
					renderer_hit = a;
					renderer_desc = d;
				}
			}
			a->Release();
		}

		// A renderer-string match is only trusted when it is unambiguous, and so
		// is the vendor match. Two same-vendor adapters that GL_RENDERER cannot
		// separate is exactly the case where guessing would be worse than saying
		// "unknown" and taking the §2 answer.
		if (renderer_count == 1) {
			out.adapter = renderer_hit;
			out.luid = renderer_desc.AdapterLuid;
			wcsncpy_s(out.description, renderer_desc.Description, _TRUNCATE);
			out.provenance = "GL_RENDERER description match (heuristic)";
			if (vendor_hit != NULL) {
				vendor_hit->Release();
			}
			factory->Release();
			return out;
		}
		if (renderer_hit != NULL) {
			renderer_hit->Release();
		}
		if (vendor_count == 1) {
			out.adapter = vendor_hit;
			out.luid = vendor_desc.AdapterLuid;
			wcsncpy_s(out.description, vendor_desc.Description, _TRUNCATE);
			out.provenance = "GL_VENDOR PCI vendor-id match (heuristic)";
			factory->Release();
			return out;
		}
		if (vendor_hit != NULL) {
			vendor_hit->Release();
		}
	}

	factory->Release();

	/*
	 * Pass 4 — no GL evidence. Take the ADR-037 §2 answer rather than NULL.
	 * It is not "the GL adapter"; it is a deliberate, ranked, overridable
	 * choice instead of DXGI enumeration order, and the log says which it is.
	 */
	const uint32_t panel_w =
	    (c->xdev != NULL && c->xdev->hmd != NULL) ? (uint32_t)c->xdev->hmd->screens[0].w_pixels : 0;
	const uint32_t panel_h =
	    (c->xdev != NULL && c->xdev->hmd != NULL) ? (uint32_t)c->xdev->hmd->screens[0].h_pixels : 0;
	xrt::auxiliary::d3d::RenderAdapterChoice choice = xrt::auxiliary::d3d::getRenderAdapter(
	    c->panel_screen_left, c->panel_screen_top, panel_w, panel_h, D3D_FEATURE_LEVEL_11_0, U_LOGGING_INFO);
	if (choice.adapter != nullptr) {
		DXGI_ADAPTER_DESC d = {};
		if (SUCCEEDED(choice.adapter->GetDesc(&d))) {
			out.adapter = choice.adapter.detach();
			out.luid = d.AdapterLuid;
			wcsncpy_s(out.description, d.Description, _TRUNCATE);
			out.provenance = choice.from_env ? "ADR-037 §2 fallback, env-forced (GL adapter unknown)"
			                                 : "ADR-037 §2 fallback (GL adapter unknown)";
		}
	}
	return out;
}

/*!
 * Log which adapter an interop device actually landed on, with LUID and
 * provenance (the rule PR #1023 established), and shout when it is not the GL
 * context's adapter. A cross-adapter WGL_NV_DX_interop share is a real
 * performance cliff, and before #1159 it was completely invisible.
 */
static void
gl_log_interop_placement(struct comp_gl_compositor *c, const char *purpose, const struct gl_interop_adapter *chosen)
{
	if (chosen->adapter == NULL) {
		U_LOG_W(
		    "ADR-037 §5 GL interop device (%s): adapter UNRESOLVED — created on the DXGI default "
		    "(#1159)",
		    purpose);
		return;
	}

	U_LOG_W("ADR-037 §5 GL interop device (%s): '%ls' LUID=%08lx:%08lx (%s) (#1159)", purpose, chosen->description,
	        (unsigned long)chosen->luid.HighPart, (unsigned long)chosen->luid.LowPart, chosen->provenance);

	if (c->gl_context_luid_valid && !chosen->confirmed_same_as_gl) {
		U_LOG_W(
		    "ADR-037 §5: GL interop device (%s) is on LUID=%08lx:%08lx but the GL context runs on "
		    "LUID=%08lx:%08lx — CROSS-ADAPTER interop; every share/copy crosses the bus, every frame "
		    "(#1159)",
		    purpose, (unsigned long)chosen->luid.HighPart, (unsigned long)chosen->luid.LowPart,
		    (unsigned long)c->gl_context_luid.HighPart, (unsigned long)c->gl_context_luid.LowPart);
	}
}

/*!
 * Once per GL session: what the GL context landed on, what ADR-037 §2 would
 * have picked, and the standing limitation that the runtime cannot make those
 * two agree. Without this line a GL session's placement reads like an
 * unexplained fallback instead of a documented one (ADR-037 §5).
 */
static void
gl_log_placement_advisory_once(struct comp_gl_compositor *c, int32_t screen_left, int32_t screen_top)
{
	c->panel_screen_left = screen_left;
	c->panel_screen_top = screen_top;
	c->gl_context_luid_valid = gl_query_context_luid(&c->gl_context_luid);

	const uint32_t panel_w =
	    (c->xdev != NULL && c->xdev->hmd != NULL) ? (uint32_t)c->xdev->hmd->screens[0].w_pixels : 0;
	const uint32_t panel_h =
	    (c->xdev != NULL && c->xdev->hmd != NULL) ? (uint32_t)c->xdev->hmd->screens[0].h_pixels : 0;
	xrt::auxiliary::d3d::RenderAdapterChoice render = xrt::auxiliary::d3d::getRenderAdapter(
	    screen_left, screen_top, panel_w, panel_h, D3D_FEATURE_LEVEL_11_0, U_LOGGING_INFO);

	DXGI_ADAPTER_DESC rdesc = {};
	bool have_render = render.adapter != nullptr && SUCCEEDED(render.adapter->GetDesc(&rdesc));

	if (c->gl_context_luid_valid) {
		const bool same = have_render && rdesc.AdapterLuid.HighPart == c->gl_context_luid.HighPart &&
		                  rdesc.AdapterLuid.LowPart == c->gl_context_luid.LowPart;
		U_LOG_W(
		    "ADR-037 §5 GL placement is OS-ADVISORY: OpenGL exposes no adapter-selection API, so the "
		    "driver (+ the per-exe UserGpuPreferences pin) decides. GL context is on LUID=%08lx:%08lx "
		    "(%s); ADR-037 §2 would pick '%ls' LUID=%08lx:%08lx (%s) — %s. The runtime follows the GL "
		    "context with its interop devices; it cannot move the context. (#1159)",
		    (unsigned long)c->gl_context_luid.HighPart, (unsigned long)c->gl_context_luid.LowPart,
		    glGetString != NULL ? (const char *)glGetString(GL_RENDERER) : "unknown renderer",
		    have_render ? rdesc.Description : L"<unavailable>",
		    have_render ? (unsigned long)rdesc.AdapterLuid.HighPart : 0UL,
		    have_render ? (unsigned long)rdesc.AdapterLuid.LowPart : 0UL,
		    have_render ? render.provenance : "unresolved",
		    same ? "MATCH" : (have_render ? "DIVERGES" : "unverified"));
	} else {
		U_LOG_W(
		    "ADR-037 §5 GL placement is OS-ADVISORY: OpenGL exposes no adapter-selection API, so the "
		    "driver (+ the per-exe UserGpuPreferences pin) decides. This driver does not report "
		    "GL_DEVICE_LUID_EXT (no GL_EXT_memory_object_win32), so the GL context's adapter is NOT "
		    "reliably knowable here — interop devices fall back to the GL_VENDOR/GL_RENDERER match, "
		    "then to ADR-037 §2 ('%ls', %s). Renderer: %s. (#1159)",
		    have_render ? rdesc.Description : L"<unavailable>", have_render ? render.provenance : "unresolved",
		    glGetString != NULL ? (const char *)glGetString(GL_RENDERER) : "unknown renderer");
	}
}

//! One (create device on `adapter`, open the app's shared texture) attempt.
//! Leaves nothing behind on failure.
static bool
gl_try_shared_texture_device(struct comp_gl_compositor *c, IDXGIAdapter *adapter, void *shared_texture_handle)
{
	ID3D11Device *dev = NULL;
	ID3D11DeviceContext *ctx = NULL;
	HRESULT hr = D3D11CreateDevice(adapter, adapter != NULL ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE,
	                               NULL, 0, NULL, 0, D3D11_SDK_VERSION, &dev, NULL, &ctx);
	if (FAILED(hr) || dev == NULL) {
		if (ctx != NULL) {
			ctx->Release();
		}
		if (dev != NULL) {
			dev->Release();
		}
		return false;
	}

	ID3D11Texture2D *tex = NULL;
	hr = dev->OpenSharedResource((HANDLE)shared_texture_handle, __uuidof(ID3D11Texture2D), (void **)&tex);
	if (FAILED(hr) || tex == NULL) {
		ctx->Release();
		dev->Release();
		return false;
	}

	c->dx_device = dev;
	c->dx_context = ctx;
	c->dx_shared_texture = tex;
	return true;
}

/*!
 * Create the D3D11 device that opens and uploads the app's shared texture, on a
 * deliberately chosen adapter (#1159), and open the texture with it.
 *
 * `OpenSharedResource` is itself the placement oracle here: a D3D11 shared
 * handle can only be opened by a device on the **same adapter as the device
 * that created it**. So "the right adapter" for this device is not a
 * preference, it is a hard requirement set by the app — and success is proof.
 * The preferred adapter (the GL context's, per gl_resolve_interop_adapter) is
 * tried first because that is the one the rest of the compositor works on;
 * every other hardware adapter is then tried in turn, so a mismatch degrades to
 * a loud cross-adapter warning instead of a dead session. Before #1159 this was
 * a single NULL-adapter attempt: right by luck, or fatal.
 */
static bool
gl_create_shared_texture_device(struct comp_gl_compositor *c, void *shared_texture_handle)
{
	struct gl_interop_adapter placed = gl_resolve_interop_adapter(c, "shared-texture upload");
	gl_log_interop_placement(c, "shared-texture upload", &placed);

	bool tried_placed = false;
	if (placed.adapter != NULL) {
		bool ok = gl_try_shared_texture_device(c, placed.adapter, shared_texture_handle);
		placed.adapter->Release();
		placed.adapter = NULL;
		tried_placed = true;
		if (ok) {
			return true;
		}
		U_LOG_W(
		    "GL shared texture: could not be opened on the resolved adapter '%ls' LUID=%08lx:%08lx — "
		    "the app created it on a DIFFERENT adapter; searching (#1159)",
		    placed.description, (unsigned long)placed.luid.HighPart, (unsigned long)placed.luid.LowPart);
	}

	IDXGIFactory1 *factory = NULL;
	if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory)) && factory != NULL) {
		IDXGIAdapter1 *a = NULL;
		for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
			DXGI_ADAPTER_DESC1 d = {};
			if (FAILED(a->GetDesc1(&d)) || (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
				a->Release();
				continue;
			}
			if (tried_placed && d.AdapterLuid.HighPart == placed.luid.HighPart &&
			    d.AdapterLuid.LowPart == placed.luid.LowPart) {
				a->Release(); // already tried above
				continue;
			}
			bool ok = gl_try_shared_texture_device(c, a, shared_texture_handle);
			a->Release();
			if (ok) {
				factory->Release();
				/*
				 * Loud on purpose. The upload itself still works (it goes
				 * through system memory), but the app's present surface and
				 * the GL context are on different GPUs, so the frame crosses
				 * the bus once more than it should — and that is a placement
				 * fact about the app, not about us.
				 */
				U_LOG_W(
				    "ADR-037 §5: GL shared-texture device landed on '%ls' LUID=%08lx:%08lx, "
				    "which is NOT the GL context's adapter — CROSS-ADAPTER handoff; the app "
				    "created its present surface on another GPU (#1159)",
				    d.Description, (unsigned long)d.AdapterLuid.HighPart,
				    (unsigned long)d.AdapterLuid.LowPart);
				return true;
			}
		}
		factory->Release();
	}

	// Last resort: exactly the pre-#1159 call, so nothing that used to work stops.
	if (gl_try_shared_texture_device(c, NULL, shared_texture_handle)) {
		U_LOG_W(
		    "GL shared texture: opened on the DXGI default adapter after the resolved and enumerated "
		    "adapters all failed (#1159)");
		return true;
	}

	return false;
}
#endif // XRT_OS_WINDOWS


/*
 *
 * Transparent-background present path (Windows: DComp + WGL_NV_DX_interop2).
 *
 * Mirrors what the D3D11/D3D12/VK native compositors do for transparent desktop
 * composition: route the compositor's output through a flip-model DXGI swapchain
 * created with DXGI_ALPHA_MODE_PREMULTIPLIED and bound to the app's HWND via
 * DirectComposition, so DWM blends per-pixel alpha (alpha-0 pixels show the
 * desktop through the window) without any chroma-key trick.
 *
 * GL is special: it can't render to a DXGI swapchain back buffer directly. A
 * prior attempt (PR #3b, reverted in commit 670d0158d) registered the
 * flip-model back buffers themselves as GL FBOs via wglDXRegisterObjectNV and
 * had the DP weave straight into them — on the dev hardware (RTX 3080 + Win11)
 * those GL writes never became visible. That is the known WGL_NV_DX_interop2 ->
 * *flip-model* swapchain back-buffer incompatibility. The revert confirmed the
 * useful split: D3D11 RTV writes (ClearRenderTargetView) to the back buffer DID
 * present; only GL-interop writes (and CopyResource) into it failed.
 *
 * So this path composes the two halves that ARE proven on this hardware:
 *   1. GL weaves into an OFF-SCREEN interop transit texture — the exact path the
 *      runtime already ships for _texture apps (register an off-screen
 *      ID3D11Texture2D as a GL FBO, lock / render / unlock).
 *   2. A D3D11 fullscreen-triangle shader blit (an RTV write — proven) samples
 *      that transit texture and draws it into the flip-model DComp back buffer.
 *   3. swapchain->Present + dcomp_device->Commit.
 * No GL write to a flip-model back buffer; no CopyResource.
 *
 * Gated on (transparent_background && hwnd != NULL && !owns_window): the app's
 * HWND must carry WS_EX_NOREDIRECTIONBITMAP (set by the app, e.g.
 * cube_handle_gl_win), and runtime-hosted GL windows are out of scope for now.
 * Any setup failure (no WGL_NV_DX_interop2, no DComp, etc.) leaves dcomp_active
 * false and the compositor falls back to the opaque SwapBuffers path.
 */

#ifdef XRT_OS_WINDOWS
// Inline HLSL for the transit-texture -> back-buffer blit. Fullscreen triangle
// from SV_VertexID; V is flipped because the GL transit texture is bottom-up.
static const char *kDcompBlitHLSL =
    "Texture2D gTex : register(t0);\n"
    "SamplerState gSamp : register(s0);\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "VSOut vs_main(uint vid : SV_VertexID) {\n"
    "  VSOut o;\n"
    "  float2 p = float2((vid << 1) & 2, vid & 2);\n"      // (0,0),(2,0),(0,2)
    "  o.pos = float4(p * float2(2,-2) + float2(-1,1), 0, 1);\n"
    "  o.uv  = float2(p.x, 1.0 - p.y);\n"                  // flip V (GL bottom-up)
    "  return o;\n"
    "}\n"
    "float4 ps_main(VSOut i) : SV_TARGET {\n"
    "  return gTex.Sample(gSamp, i.uv);\n"                 // already premultiplied
    "}\n";

// Tear down the DComp present path. Safe to call when !dcomp_active.
static void
gl_destroy_dcomp_present(struct comp_gl_compositor *c)
{
	if (c->dcomp_transit_iop != NULL && c->pfn_wglDXUnregisterObjectNV != NULL &&
	    c->dcomp_dx_interop_device != NULL) {
		c->pfn_wglDXUnregisterObjectNV(c->dcomp_dx_interop_device, c->dcomp_transit_iop);
		c->dcomp_transit_iop = NULL;
	}
	if (c->dcomp_transit_fbo != 0) {
		glDeleteFramebuffers(1, &c->dcomp_transit_fbo);
		c->dcomp_transit_fbo = 0;
	}
	if (c->dcomp_transit_gl_tex != 0) {
		glDeleteTextures(1, &c->dcomp_transit_gl_tex);
		c->dcomp_transit_gl_tex = 0;
	}
	if (c->dcomp_dx_interop_device != NULL && c->pfn_wglDXCloseDeviceNV != NULL) {
		c->pfn_wglDXCloseDeviceNV(c->dcomp_dx_interop_device);
		c->dcomp_dx_interop_device = NULL;
	}
	// P0.3 (#573) — readback fallback resources.
	if (c->dcomp_readback_gl_fbo != 0) { glDeleteFramebuffers(1, &c->dcomp_readback_gl_fbo); c->dcomp_readback_gl_fbo = 0; }
	if (c->dcomp_readback_gl_tex != 0) { glDeleteTextures(1, &c->dcomp_readback_gl_tex);     c->dcomp_readback_gl_tex = 0; }
	if (c->dcomp_readback_srv) { c->dcomp_readback_srv->Release(); c->dcomp_readback_srv = NULL; }
	if (c->dcomp_readback_tex) { c->dcomp_readback_tex->Release(); c->dcomp_readback_tex = NULL; }
	if (c->dcomp_readback_cpu) { free(c->dcomp_readback_cpu);      c->dcomp_readback_cpu = NULL; }
	if (c->dcomp_samp)         { c->dcomp_samp->Release();         c->dcomp_samp = NULL; }
	if (c->dcomp_ps)           { c->dcomp_ps->Release();           c->dcomp_ps = NULL; }
	if (c->dcomp_vs)           { c->dcomp_vs->Release();           c->dcomp_vs = NULL; }
	if (c->dcomp_transit_srv)  { c->dcomp_transit_srv->Release();  c->dcomp_transit_srv = NULL; }
	if (c->dcomp_transit_tex)  { c->dcomp_transit_tex->Release();  c->dcomp_transit_tex = NULL; }
	if (c->dcomp_visual)       { c->dcomp_visual->Release();       c->dcomp_visual = NULL; }
	if (c->dcomp_target)       { c->dcomp_target->Release();       c->dcomp_target = NULL; }
	if (c->dcomp_device)       { c->dcomp_device->Release();       c->dcomp_device = NULL; }
	if (c->dcomp_swapchain)    { c->dcomp_swapchain->Release();    c->dcomp_swapchain = NULL; }
	if (c->dcomp_dx_context)   { c->dcomp_dx_context->Release();   c->dcomp_dx_context = NULL; }
	if (c->dcomp_dx_device)    { c->dcomp_dx_device->Release();    c->dcomp_dx_device = NULL; }
	c->dcomp_active = false;
	c->dcomp_readback_active = false;
}

// Shared D3D11 / DComp / blit setup used by BOTH the interop and the no-interop
// readback present paths (#573 P0.3): a dedicated D3D11 device, a flip-model
// PREMULTIPLIED composition swapchain bound to the HWND via DirectComposition, and
// the fullscreen-triangle blit pipeline. The source texture and per-frame upload
// differ between the two paths and are set up by the callers. Returns false (left
// torn down) on any failure.
static bool
gl_setup_dcomp_common(struct comp_gl_compositor *c, HWND hwnd, uint32_t w, uint32_t h)
{
	// 1. Dedicated D3D11 device for the present bridge, on a DELIBERATELY chosen
	//    adapter (#1159). This device is handed to wglDXOpenDeviceNV by the
	//    interop path, so it has to be the GL context's adapter or the share is
	//    cross-adapter — and on the readback fallback it is the device that
	//    receives every uploaded frame. Passing NULL here used to let DXGI
	//    enumeration order decide. An unresolved adapter (NULL) still works:
	//    that is exactly today's behaviour, and it is logged as such.
	struct gl_interop_adapter placed = gl_resolve_interop_adapter(c, "transparency present bridge");
	gl_log_interop_placement(c, "transparency present bridge", &placed);
	// D3D_DRIVER_TYPE_UNKNOWN is mandatory when an adapter is supplied.
	HRESULT hr = D3D11CreateDevice(
	    placed.adapter, placed.adapter != NULL ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, NULL, 0, NULL,
	    0, D3D11_SDK_VERSION, &c->dcomp_dx_device, NULL, &c->dcomp_dx_context);
	if (placed.adapter != NULL) {
		placed.adapter->Release();
		placed.adapter = NULL;
	}
	if (FAILED(hr) || c->dcomp_dx_device == NULL) {
		U_LOG_W("Transparent GL: D3D11CreateDevice failed: 0x%08x — staying opaque", (unsigned)hr);
		gl_destroy_dcomp_present(c);
		return false;
	}

	// 2. Flip-model composition swapchain (PREMULTIPLIED alpha).
	IDXGIFactory2 *factory = NULL;
	hr = CreateDXGIFactory2(0, __uuidof(IDXGIFactory2), (void **)&factory);
	if (FAILED(hr) || factory == NULL) {
		U_LOG_W("Transparent GL: CreateDXGIFactory2 failed: 0x%08x", (unsigned)hr);
		gl_destroy_dcomp_present(c);
		return false;
	}
	DXGI_SWAP_CHAIN_DESC1 scd = {};
	scd.Width = w;
	scd.Height = h;
	scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	scd.SampleDesc.Count = 1;
	scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	scd.BufferCount = 2;
	scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
	scd.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
	hr = factory->CreateSwapChainForComposition(c->dcomp_dx_device, &scd, NULL,
	                                            &c->dcomp_swapchain);
	factory->Release();
	if (FAILED(hr) || c->dcomp_swapchain == NULL) {
		U_LOG_W("Transparent GL: CreateSwapChainForComposition failed: 0x%08x", (unsigned)hr);
		gl_destroy_dcomp_present(c);
		return false;
	}

	// 3. Bind the swapchain to the HWND through DirectComposition.
	hr = DCompositionCreateDevice2(NULL, __uuidof(IDCompositionDevice),
	                               (void **)&c->dcomp_device);
	if (SUCCEEDED(hr)) hr = c->dcomp_device->CreateTargetForHwnd(hwnd, TRUE, &c->dcomp_target);
	if (SUCCEEDED(hr)) hr = c->dcomp_device->CreateVisual(&c->dcomp_visual);
	if (SUCCEEDED(hr)) hr = c->dcomp_visual->SetContent(c->dcomp_swapchain);
	if (SUCCEEDED(hr)) hr = c->dcomp_target->SetRoot(c->dcomp_visual);
	if (SUCCEEDED(hr)) hr = c->dcomp_device->Commit();
	if (FAILED(hr)) {
		U_LOG_W("Transparent GL: DirectComposition bind failed: 0x%08x", (unsigned)hr);
		gl_destroy_dcomp_present(c);
		return false;
	}

	// 4. Compile the fullscreen-triangle blit pipeline.
	ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
	hr = D3DCompile(kDcompBlitHLSL, strlen(kDcompBlitHLSL), "dcomp_blit", NULL, NULL,
	                "vs_main", "vs_5_0", 0, 0, &vsb, &err);
	if (FAILED(hr)) {
		U_LOG_W("Transparent GL: blit VS compile failed: 0x%08x %s", (unsigned)hr,
		        err ? (const char *)err->GetBufferPointer() : "");
		if (err) err->Release();
		gl_destroy_dcomp_present(c);
		return false;
	}
	if (err) { err->Release(); err = NULL; }
	hr = D3DCompile(kDcompBlitHLSL, strlen(kDcompBlitHLSL), "dcomp_blit", NULL, NULL,
	                "ps_main", "ps_5_0", 0, 0, &psb, &err);
	if (FAILED(hr)) {
		U_LOG_W("Transparent GL: blit PS compile failed: 0x%08x %s", (unsigned)hr,
		        err ? (const char *)err->GetBufferPointer() : "");
		if (err) err->Release();
		vsb->Release();
		gl_destroy_dcomp_present(c);
		return false;
	}
	if (err) { err->Release(); err = NULL; }
	hr = c->dcomp_dx_device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(),
	                                            NULL, &c->dcomp_vs);
	if (SUCCEEDED(hr))
		hr = c->dcomp_dx_device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(),
		                                          NULL, &c->dcomp_ps);
	vsb->Release();
	psb->Release();
	if (FAILED(hr)) {
		U_LOG_W("Transparent GL: blit shader create failed: 0x%08x", (unsigned)hr);
		gl_destroy_dcomp_present(c);
		return false;
	}
	D3D11_SAMPLER_DESC sd = {};
	sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sd.MaxLOD = D3D11_FLOAT32_MAX;
	hr = c->dcomp_dx_device->CreateSamplerState(&sd, &c->dcomp_samp);
	if (FAILED(hr)) {
		U_LOG_W("Transparent GL: blit sampler failed: 0x%08x", (unsigned)hr);
		gl_destroy_dcomp_present(c);
		return false;
	}

	c->dcomp_present_w = w;
	c->dcomp_present_h = h;
	return true;
}

// No-interop readback present path (#573 P0.3). For near-extinct hardware/drivers
// without WGL_NV_DX_interop2: GL can't share a texture with D3D11, so the weave
// stays on the default framebuffer and each frame we glReadPixels it → upload to a
// DYNAMIC D3D11 texture → reuse the same DComp blit. Slow (a full CPU round-trip),
// but it closes the last see-through gap so chroma-key can be deleted everywhere.
static bool
gl_setup_dcomp_readback_present(struct comp_gl_compositor *c, HWND hwnd, uint32_t w, uint32_t h)
{
	if (w == 0 || h == 0) {
		return false;
	}
	if (!gl_setup_dcomp_common(c, hwnd, w, h)) {
		return false;
	}

	// DYNAMIC (CPU-write) source texture + SRV. Uploaded from glReadPixels each
	// frame; row 0 = GL bottom row, matching the interop transit's orientation so
	// the existing blit shader's V-flip is correct.
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = w;
	td.Height = h;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DYNAMIC;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
	HRESULT hr = c->dcomp_dx_device->CreateTexture2D(&td, NULL, &c->dcomp_readback_tex);
	if (FAILED(hr)) {
		U_LOG_W("Transparent GL: readback CreateTexture2D failed: 0x%08x", (unsigned)hr);
		gl_destroy_dcomp_present(c);
		return false;
	}
	hr = c->dcomp_dx_device->CreateShaderResourceView(c->dcomp_readback_tex, NULL,
	                                                  &c->dcomp_readback_srv);
	if (FAILED(hr)) {
		U_LOG_W("Transparent GL: readback SRV failed: 0x%08x", (unsigned)hr);
		gl_destroy_dcomp_present(c);
		return false;
	}
	c->dcomp_readback_cpu = (uint8_t *)malloc((size_t)w * h * 4);
	if (c->dcomp_readback_cpu == NULL) {
		U_LOG_W("Transparent GL: readback CPU buffer alloc failed (%ux%u)", w, h);
		gl_destroy_dcomp_present(c);
		return false;
	}

	// Dedicated RGBA8 GL weave target + FBO (alpha-preserving, unlike FBO 0).
	glGenTextures(1, &c->dcomp_readback_gl_tex);
	glBindTexture(GL_TEXTURE_2D, c->dcomp_readback_gl_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(GL_TEXTURE_2D, 0);
	glGenFramebuffers(1, &c->dcomp_readback_gl_fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, c->dcomp_readback_gl_fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
	                       c->dcomp_readback_gl_tex, 0);
	GLenum fbst = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	if (fbst != GL_FRAMEBUFFER_COMPLETE) {
		U_LOG_W("Transparent GL: readback FBO incomplete: 0x%x", (unsigned)fbst);
		gl_destroy_dcomp_present(c);
		return false;
	}

	c->dcomp_readback_active = true;
	U_LOG_W("Transparent GL: NO-INTEROP readback present path active (%ux%u) — glReadPixels → "
	        "D3D11 dynamic upload → DComp blit (slow fallback for hardware without "
	        "WGL_NV_DX_interop2)", w, h);
	return true;
}

// Initialize the DComp + WGL_NV_DX_interop2 present path. Returns false on any
// failure (caller stays on the opaque SwapBuffers path); always leaves the
// struct in a consistent torn-down state on false. When WGL_NV_DX_interop2 is
// unavailable (or DISPLAYXR_GL_FORCE_READBACK is set), falls back to the no-interop
// glReadPixels readback path (#573 P0.3) instead of staying opaque.
static bool
gl_setup_dcomp_present(struct comp_gl_compositor *c, HWND hwnd, uint32_t w, uint32_t h)
{
	if (w == 0 || h == 0) {
		return false;
	}

	// Debug/verification knob: force the no-interop readback path even on hardware
	// that has WGL_NV_DX_interop2, so the fallback can be exercised on dev GPUs.
	const char *force_readback = getenv("DISPLAYXR_GL_FORCE_READBACK");
	if (force_readback != NULL && *force_readback != '\0' && *force_readback != '0') {
		U_LOG_W("Transparent GL: DISPLAYXR_GL_FORCE_READBACK set — using no-interop readback path");
		return gl_setup_dcomp_readback_present(c, hwnd, w, h);
	}

	// 1. WGL_NV_DX_interop2 entry points (may already be loaded by the
	//    shared-texture path; load defensively).
	if (c->pfn_wglDXOpenDeviceNV == NULL) {
		c->pfn_wglDXOpenDeviceNV = (PFN_wglDXOpenDeviceNV)wglGetProcAddress("wglDXOpenDeviceNV");
		c->pfn_wglDXCloseDeviceNV = (PFN_wglDXCloseDeviceNV)wglGetProcAddress("wglDXCloseDeviceNV");
		c->pfn_wglDXRegisterObjectNV = (PFN_wglDXRegisterObjectNV)wglGetProcAddress("wglDXRegisterObjectNV");
		c->pfn_wglDXUnregisterObjectNV = (PFN_wglDXUnregisterObjectNV)wglGetProcAddress("wglDXUnregisterObjectNV");
		c->pfn_wglDXLockObjectsNV = (PFN_wglDXLockObjectsNV)wglGetProcAddress("wglDXLockObjectsNV");
		c->pfn_wglDXUnlockObjectsNV = (PFN_wglDXUnlockObjectsNV)wglGetProcAddress("wglDXUnlockObjectsNV");
	}
	if (c->pfn_wglDXOpenDeviceNV == NULL || c->pfn_wglDXRegisterObjectNV == NULL ||
	    c->pfn_wglDXLockObjectsNV == NULL || c->pfn_wglDXUnlockObjectsNV == NULL ||
	    c->pfn_wglDXCloseDeviceNV == NULL || c->pfn_wglDXUnregisterObjectNV == NULL) {
		U_LOG_W("Transparent GL: WGL_NV_DX_interop2 unavailable on this GPU/driver — "
		        "using no-interop readback present path");
		return gl_setup_dcomp_readback_present(c, hwnd, w, h);
	}

	// 2. Dedicated D3D11 device + swapchain + DComp bind + blit pipeline (shared).
	if (!gl_setup_dcomp_common(c, hwnd, w, h)) {
		return false;
	}

	// 3. Open the D3D11 device for GL interop.
	c->dcomp_dx_interop_device = c->pfn_wglDXOpenDeviceNV(c->dcomp_dx_device);
	if (c->dcomp_dx_interop_device == NULL) {
		U_LOG_W("Transparent GL: wglDXOpenDeviceNV failed: %lu — staying opaque", GetLastError());
		gl_destroy_dcomp_present(c);
		return false;
	}

	// 4. Off-screen transit texture (RT + SRV) and its GL interop view + FBO.
	D3D11_TEXTURE2D_DESC td = {};
	td.Width = w;
	td.Height = h;
	td.MipLevels = 1;
	td.ArraySize = 1;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	HRESULT hr = c->dcomp_dx_device->CreateTexture2D(&td, NULL, &c->dcomp_transit_tex);
	if (FAILED(hr)) {
		U_LOG_W("Transparent GL: transit CreateTexture2D failed: 0x%08x", (unsigned)hr);
		gl_destroy_dcomp_present(c);
		return false;
	}
	hr = c->dcomp_dx_device->CreateShaderResourceView(c->dcomp_transit_tex, NULL,
	                                                  &c->dcomp_transit_srv);
	if (FAILED(hr)) {
		U_LOG_W("Transparent GL: transit SRV failed: 0x%08x", (unsigned)hr);
		gl_destroy_dcomp_present(c);
		return false;
	}
	glGenTextures(1, &c->dcomp_transit_gl_tex);
	c->dcomp_transit_iop = c->pfn_wglDXRegisterObjectNV(
	    c->dcomp_dx_interop_device, c->dcomp_transit_tex, c->dcomp_transit_gl_tex,
	    GL_TEXTURE_2D, WGL_ACCESS_READ_WRITE_NV);
	if (c->dcomp_transit_iop == NULL) {
		U_LOG_W("Transparent GL: wglDXRegisterObjectNV(transit) failed: %lu", GetLastError());
		gl_destroy_dcomp_present(c);
		return false;
	}
	// Build the FBO around the transit GL texture (lock while attaching).
	glGenFramebuffers(1, &c->dcomp_transit_fbo);
	c->pfn_wglDXLockObjectsNV(c->dcomp_dx_interop_device, 1, &c->dcomp_transit_iop);
	glBindFramebuffer(GL_FRAMEBUFFER, c->dcomp_transit_fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
	                       c->dcomp_transit_gl_tex, 0);
	GLenum fbst = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	c->pfn_wglDXUnlockObjectsNV(c->dcomp_dx_interop_device, 1, &c->dcomp_transit_iop);
	if (fbst != GL_FRAMEBUFFER_COMPLETE) {
		U_LOG_W("Transparent GL: transit FBO incomplete: 0x%x", (unsigned)fbst);
		gl_destroy_dcomp_present(c);
		return false;
	}

	c->dcomp_active = true;
	U_LOG_W("Transparent GL: DComp present path active (%ux%u, FLIP_DISCARD + PREMULTIPLIED + "
	        "off-screen interop transit + D3D11 blit)", w, h);
	return true;
}

// Shared D3D11 blit-and-present: draw @p srv into the current DComp back buffer via
// the fullscreen-triangle pipeline, then Present + Commit. Used by both the interop
// (transit SRV) and readback (dynamic SRV) present paths.
static void
gl_dcomp_blit_srv_present(struct comp_gl_compositor *c, ID3D11ShaderResourceView *srv)
{
	ID3D11Texture2D *bb = NULL;
	HRESULT hr = c->dcomp_swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb);
	if (FAILED(hr) || bb == NULL) {
		U_LOG_W("Transparent GL: GetBuffer failed: 0x%08x", (unsigned)hr);
		return;
	}
	ID3D11RenderTargetView *rtv = NULL;
	hr = c->dcomp_dx_device->CreateRenderTargetView(bb, NULL, &rtv);
	bb->Release();
	if (FAILED(hr) || rtv == NULL) {
		U_LOG_W("Transparent GL: back-buffer RTV failed: 0x%08x", (unsigned)hr);
		return;
	}

	ID3D11DeviceContext *ctx = c->dcomp_dx_context;
	D3D11_VIEWPORT vp = {};
	vp.Width = (float)c->dcomp_present_w;
	vp.Height = (float)c->dcomp_present_h;
	vp.MaxDepth = 1.0f;
	ctx->OMSetRenderTargets(1, &rtv, NULL);
	ctx->RSSetViewports(1, &vp);
	ctx->IASetInputLayout(NULL);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->VSSetShader(c->dcomp_vs, NULL, 0);
	ctx->PSSetShader(c->dcomp_ps, NULL, 0);
	ctx->PSSetShaderResources(0, 1, &srv);
	ctx->PSSetSamplers(0, 1, &c->dcomp_samp);
	ctx->Draw(3, 0);
	// Unbind the SRV so the next frame's interop lock isn't held by the context.
	ID3D11ShaderResourceView *nullsrv = NULL;
	ctx->PSSetShaderResources(0, 1, &nullsrv);
	ctx->OMSetRenderTargets(0, NULL, NULL);
	ctx->Flush();
	rtv->Release();

	hr = c->dcomp_swapchain->Present(1, 0);
	if (FAILED(hr)) {
		U_LOG_W("Transparent GL: swapchain Present failed: 0x%08x", (unsigned)hr);
	}
	c->dcomp_device->Commit();
}

// Per-frame (interop path): blit the (already GL-woven) transit texture into the
// current DComp back buffer, then Present + Commit.
static void
gl_dcomp_present_frame(struct comp_gl_compositor *c)
{
	gl_dcomp_blit_srv_present(c, c->dcomp_transit_srv);
}

// Per-frame (no-interop readback path): read the woven default framebuffer back to
// the CPU, upload into the DYNAMIC D3D11 texture, then blit + Present + Commit.
static void
gl_dcomp_readback_present_frame(struct comp_gl_compositor *c)
{
	const uint32_t w = c->dcomp_present_w, h = c->dcomp_present_h;
	if (c->dcomp_readback_cpu == NULL || c->dcomp_readback_tex == NULL) {
		return;
	}

	// 1. Read the dedicated RGBA weave FBO (bottom-up, alpha preserved — unlike
	//    FBO 0). Bind it explicitly as the read framebuffer so we don't depend on
	//    whatever was last bound.
	glBindFramebuffer(GL_READ_FRAMEBUFFER, c->dcomp_readback_gl_fbo);
	glReadBuffer(GL_COLOR_ATTACHMENT0);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, c->dcomp_readback_cpu);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);

	// 2. Upload to the DYNAMIC texture (respect the driver's row pitch). Row 0 =
	//    glReadPixels bottom row = the interop transit's orientation, so the blit
	//    shader's V-flip yields the correct image.
	D3D11_MAPPED_SUBRESOURCE map = {};
	HRESULT hr = c->dcomp_dx_context->Map(c->dcomp_readback_tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &map);
	if (FAILED(hr)) {
		U_LOG_W("Transparent GL: readback Map failed: 0x%08x", (unsigned)hr);
		return;
	}
	const uint8_t *src = c->dcomp_readback_cpu;
	uint8_t *dst = (uint8_t *)map.pData;
	const size_t row_bytes = (size_t)w * 4;
	for (uint32_t y = 0; y < h; ++y) {
		memcpy(dst + (size_t)y * map.RowPitch, src + (size_t)y * row_bytes, row_bytes);
	}
	c->dcomp_dx_context->Unmap(c->dcomp_readback_tex, 0);

	// 3. Blit + Present through DComp.
	gl_dcomp_blit_srv_present(c, c->dcomp_readback_srv);

	// Log the per-frame readback cost once (it's the whole reason this path is the
	// last-resort fallback).
	static int logged = 0;
	if (!logged) {
		logged = 1;
		U_LOG_W("Transparent GL: readback present active — full %ux%u glReadPixels + CPU upload "
		        "per frame (no-interop fallback cost)", w, h);
	}
}
#endif // XRT_OS_WINDOWS



/*
 *
 * GL helpers
 *
 */

/*!
 * Compile one shader stage from one or two source strings, concatenated by GL
 * itself — `glShaderSource` takes an ARRAY, so no std::string and no second
 * copy of anything.
 *
 * #1602 is the reason it exists: the two equirect2 fragment variants
 * (sampler2D / sampler2DArray) are ONE shared ray/sphere body plus a
 * per-variant preamble that declares the sampler and `#define`s the sample
 * expression. That is how GL expresses what the HLSL does with `DXR_LAYERED`
 * and D3DCompile's `defines` parameter — GLSL has no equivalent compile-time
 * define channel, and duplicating ~40 lines of march per variant is exactly
 * what that #ifdef exists to avoid.
 *
 * @param part_b NULL for a single-string stage (every other program here).
 */
static GLuint
compile_shader_parts(GLenum type, const char *part_a, const char *part_b)
{
	const char *sources[2] = {part_a, part_b};
	const GLsizei count = part_b != NULL ? 2 : 1;

	GLuint shader = glCreateShader(type);
	glShaderSource(shader, count, sources, NULL);
	glCompileShader(shader);

	GLint ok = 0;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log_buf[512];
		glGetShaderInfoLog(shader, sizeof(log_buf), NULL, log_buf);
		U_LOG_E("Shader compile error: %s", log_buf);
		glDeleteShader(shader);
		return 0;
	}
	return shader;
}

//! @copydoc compile_shader_parts
static GLuint
compile_shader(GLenum type, const char *source)
{
	return compile_shader_parts(type, source, NULL);
}

//! Link a program whose FRAGMENT stage is @p fs_a followed by @p fs_b
//! (@p fs_b NULL for the one-string case). See compile_shader_parts().
static GLuint
create_program_parts(const char *vs_src, const char *fs_a, const char *fs_b)
{
	GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
	GLuint fs = compile_shader_parts(GL_FRAGMENT_SHADER, fs_a, fs_b);
	if (!vs || !fs) {
		if (vs) glDeleteShader(vs);
		if (fs) glDeleteShader(fs);
		return 0;
	}

	GLuint prog = glCreateProgram();
	glAttachShader(prog, vs);
	glAttachShader(prog, fs);
	glLinkProgram(prog);
	glDeleteShader(vs);
	glDeleteShader(fs);

	GLint ok = 0;
	glGetProgramiv(prog, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log_buf[512];
		glGetProgramInfoLog(prog, sizeof(log_buf), NULL, log_buf);
		U_LOG_E("Program link error: %s", log_buf);
		glDeleteProgram(prog);
		return 0;
	}
	return prog;
}

//! @copydoc create_program_parts
static GLuint
create_program(const char *vs_src, const char *fs_src)
{
	return create_program_parts(vs_src, fs_src, NULL);
}

/*!
 * Write identity into a blit program's colour scale/bias (#1621).
 *
 * GL uniform state is per-PROGRAM and persists, and the default value of an
 * unwritten uniform is zero — which for a multiplier means every pixel black.
 * So identity is written once after link, and the one loop that folds an
 * OPAQUE_COVER alpha-of-one into these restores identity afterwards.
 */
static void
gl_seed_blit_color_identity(GLuint prog)
{
	if (prog == 0) {
		return;
	}
	glUseProgram(prog);
	glUniform4f(glGetUniformLocation(prog, "u_color_scale"), 1.0f, 1.0f, 1.0f, 1.0f);
	glUniform4f(glGetUniformLocation(prog, "u_color_bias"), 0.0f, 0.0f, 0.0f, 0.0f);
	glUseProgram(0);
}

/*!
 * Bind the GL blend state that implements one shared blend mode (#1621).
 *
 * REPLACE and OPAQUE_COVER share BLENDING OFF and differ only in the ALPHA THE
 * FRAGMENT SHADER EMITS:
 *
 *  - REPLACE is the tile's base blit and writes the source RGBA verbatim.
 *    Forcing dst.a to 1 there would break the compose-under contract a
 *    transparent-background app's first blit depends on (#225).
 *  - OPAQUE_COVER is a LATER unflagged layer, whose alpha the spec treats as
 *    one; comp_layer_blend_fold_opaque_cover() makes the shader emit it. No
 *    fixed-function blend factor can synthesise a constant one — GL_ONE/GL_ZERO
 *    gives src.a and a colour-only write mask preserves dst.a instead of
 *    raising it (see the enum in comp_layer_view_camera.h).
 *
 * So every caller that can produce OPAQUE_COVER must fold the mode into its
 * colour scale/bias as well as call this.
 *
 * The alpha factors are GL_ONE / GL_ONE_MINUS_SRC_ALPHA in both blended modes
 * so the source's own transparency survives into the atlas; the modes differ
 * only in the source RGB factor.
 */
static void
gl_apply_blend_mode(enum comp_layer_blend_mode mode)
{
	switch (mode) {
	case COMP_LAYER_BLEND_PREMULTIPLIED:
		glEnable(GL_BLEND);
		glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		break;
	case COMP_LAYER_BLEND_STRAIGHT:
		glEnable(GL_BLEND);
		glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
		break;
	case COMP_LAYER_BLEND_REPLACE:
	case COMP_LAYER_BLEND_OPAQUE_COVER:
	default: glDisable(GL_BLEND); break;
	}
}

static GLenum
xrt_format_to_gl_internal(int64_t fmt)
{
	// GL internal format enums
	switch (fmt) {
	case 0x8058: return GL_RGBA8;          // GL_RGBA8
	case 0x8C43: return GL_SRGB8_ALPHA8;   // GL_SRGB8_ALPHA8
	case 0x881A: return GL_RGBA16F;         // GL_RGBA16F
	case 0x8814: return GL_RGBA32F;         // GL_RGBA32F
	case 0x81A5: return GL_DEPTH_COMPONENT16;
	case 0x81A6: return GL_DEPTH_COMPONENT24;
	case 0x8CAC: return GL_DEPTH_COMPONENT32F;
	case 0x88F0: return GL_DEPTH24_STENCIL8;
	case 0x8CAD: return GL_DEPTH32F_STENCIL8;
	default:     return GL_RGBA8;
	}
}

//! Pixel format/type for allocating @p internal_format with no data. Depth
//! internal formats need a depth pixel format, or glTexImage fails with
//! GL_INVALID_OPERATION and the swapchain image is left unallocated.
static void
gl_alloc_pixel_format(GLenum internal_format, GLenum *out_format, GLenum *out_type)
{
	switch (internal_format) {
	case GL_DEPTH_COMPONENT16:
	case GL_DEPTH_COMPONENT24: *out_format = GL_DEPTH_COMPONENT; *out_type = GL_UNSIGNED_INT; break;
	case GL_DEPTH_COMPONENT32F: *out_format = GL_DEPTH_COMPONENT; *out_type = GL_FLOAT; break;
	case GL_DEPTH24_STENCIL8: *out_format = GL_DEPTH_STENCIL; *out_type = GL_UNSIGNED_INT_24_8; break;
	case GL_DEPTH32F_STENCIL8:
		*out_format = GL_DEPTH_STENCIL;
		*out_type = GL_FLOAT_32_UNSIGNED_INT_24_8_REV;
		break;
	default: *out_format = GL_RGBA; *out_type = GL_UNSIGNED_BYTE; break;
	}
}

// GL_EXT_texture_sRGB_decode — not in our GLAD spec, so define the enums.
#ifndef GL_TEXTURE_SRGB_DECODE_EXT
#define GL_TEXTURE_SRGB_DECODE_EXT 0x8A48
#endif
#ifndef GL_DECODE_EXT
#define GL_DECODE_EXT 0x8A49
#endif
#ifndef GL_SKIP_DECODE_EXT
#define GL_SKIP_DECODE_EXT 0x8A4A
#endif

// True if GL_EXT_texture_sRGB_decode is present (cached; needs a current context).
static bool
gl_has_srgb_decode_ext(void)
{
	static int cached = -1;
	if (cached >= 0) {
		return cached != 0;
	}
	cached = 0;
	GLint n = 0;
	glGetIntegerv(GL_NUM_EXTENSIONS, &n);
	for (GLint i = 0; i < n; i++) {
		const GLubyte *e = glGetStringi(GL_EXTENSIONS, (GLuint)i);
		if (e != NULL && strcmp((const char *)e, "GL_EXT_texture_sRGB_decode") == 0) {
			cached = 1;
			break;
		}
	}
	return cached != 0;
}

/*!
 * #1589 — did the app request an sRGB colour swapchain?
 *
 * ADR-021 §6: the format IS the declaration. True ⟹ the bytes are
 * display-referred (encoded) and may reach the ENCODED atlas unchanged;
 * false ⟹ they are scene-linear and owe the encode, which only the compose
 * target can apply. The GL twin of comp_d3d12_swapchain_resource_is_srgb(),
 * asked by exactly the two policy questions that need it: the fast-path
 * predicate and the zero-copy colour precondition.
 *
 * Read from the app's REQUEST (`info.format`) through the same mapping the
 * texture was allocated with, so a format this backend does not know falls back
 * to GL_RGBA8 here exactly as it did there — one answer, not two.
 *
 * @note The format is the ONLY signal, and on GL it is the one an app can
 *       silently contradict: `glEnable(GL_FRAMEBUFFER_SRGB)` is opt-in, so a GL
 *       app that renders into a GL_SRGB8_ALPHA8 swapchain without enabling it
 *       stores scene-linear values in a swapchain declared display-referred.
 *       The OpenXR CTS's own GL plugin does exactly this — `RenderView()` and
 *       `ClearImageSlice()` in `graphics_plugin_opengl.cpp` bind the swapchain
 *       texture to an FBO and draw with the enable never set anywhere in its
 *       tree — which is why GradientFormatsLinearVsNonLinear cannot pass on
 *       `-G opengl` against ANY format-honest runtime: measured, its UNORM and
 *       its sRGB swapchain hold bit-identical bytes. Its own
 *       `SelectColorSwapchainFormat()` says "sRGB formats skipped due to CTS
 *       bug"; this test reaches them anyway through `GetSRGBA8Format()`. Do NOT
 *       "fix" that by making this function lie — it would un-do #1589 for every
 *       honest app and re-break the SourceAlphaBlending cases that now pass.
 */
static bool
gl_swapchain_is_srgb(const struct comp_gl_swapchain *sc)
{
	return sc != NULL && xrt_format_to_gl_internal(sc->info.format) == GL_SRGB8_ALPHA8;
}

/*!
 * #1589 — bind an app swapchain image as a layer SOURCE, in the reading this
 * frame's render target demands.
 *
 * GL has no per-view format the way D3D does: "does this sampler decode?" is
 * texture-object state (GL_EXT_texture_sRGB_decode), so the twin of D3D12's
 * `layer_source_format()` is a twin BIND rather than a twin view. Same two
 * readings, same rule for picking between them:
 *
 *   - @p compose true — the frame is painting the private GL_SRGB8_ALPHA8
 *     compose target, which encodes on write and blends in linear, so the
 *     input must BE linear: let the hardware decode an sRGB source on sample
 *     (GL_DECODE_EXT, which is also the GL default). A GL_RGBA8 source is
 *     unaffected by this parameter and already holds the linear values
 *     ADR-021 §6 says it does.
 *   - @p compose false — the fast path hands the app's bytes on UNCHANGED
 *     into the ENCODED atlas, so the sample-time decode is suppressed
 *     (GL_SKIP_DECODE_EXT). Byte-for-byte what every pre-#1589 frame did.
 *
 * ONE helper, not a decision per site: there are three of these in the atlas
 * pass (projection/zone blit, quad, window-space) and three-out-of-four is the
 * bug — a site that keeps the non-decoding bind while the target encodes emits
 * a bar a stop too bright, which is one half of every failing CTS
 * GradientFormatsLinearVsNonLinear pair.
 *
 * Without GL_EXT_texture_sRGB_decode there is no way to express the
 * non-decoding read at all, which is why the fast path is capability-gated on
 * it (see gl_frame_takes_fast_path).
 */
static void
gl_bind_layer_source(GLenum target, GLuint texture, bool compose)
{
	glBindTexture(target, texture);
	if (!gl_has_srgb_decode_ext()) {
		return;
	}
	glTexParameteri(target, GL_TEXTURE_SRGB_DECODE_EXT, compose ? GL_DECODE_EXT : GL_SKIP_DECODE_EXT);
}


/*
 *
 * Swapchain functions
 *
 */

static void
gl_swapchain_destroy(struct xrt_swapchain *xsc)
{
	struct comp_gl_swapchain *sc = gl_swapchain(xsc);
	if (sc->image_count > 0) {
		glDeleteTextures(sc->image_count, sc->textures);
	}
	free(sc);
}

static xrt_result_t
gl_swapchain_acquire_image(struct xrt_swapchain *xsc, uint32_t *out_index)
{
	struct comp_gl_swapchain *sc = gl_swapchain(xsc);

	// OpenXR permits up to image_count concurrently acquired images, so the
	// ring must be able to hand out every image before any is released. The
	// old (last_released_index + 1) % image_count handed the same index out
	// twice and the state tracker rejected it as a non-ready image (#1513).
	uint32_t index = 0;
	xrt_result_t xret = comp_swapchain_ring_acquire(&sc->ring, &index);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("No free GL swapchain image: all %u are already acquired", sc->image_count);
		return xret;
	}

	*out_index = index;
	return XRT_SUCCESS;
}

static xrt_result_t
gl_swapchain_wait_image(struct xrt_swapchain *xsc, int64_t timeout_ns, uint32_t index)
{
	struct comp_gl_swapchain *sc = gl_swapchain(xsc);
	(void)timeout_ns;

	// The app owns these textures; there is no runtime-side GPU work to wait
	// on (the compositor samples them at layer_commit, after release). The
	// state tracker enforces the FIFO acquire->wait->release order, so this
	// only has to move the named image on and reject one that is not acquired.
	xrt_result_t xret = comp_swapchain_ring_wait(&sc->ring, index);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Wait on non-acquired GL swapchain image index %u (image_count=%u)", index, sc->image_count);
		return xret;
	}

	return XRT_SUCCESS;
}

static xrt_result_t
gl_swapchain_release_image(struct xrt_swapchain *xsc, uint32_t index)
{
	struct comp_gl_swapchain *sc = gl_swapchain(xsc);

	xrt_result_t xret = comp_swapchain_ring_release(&sc->ring, index);
	if (xret != XRT_SUCCESS) {
		U_LOG_E("Release of non-waited GL swapchain image index %u (image_count=%u)", index, sc->image_count);
		return xret;
	}

	return XRT_SUCCESS;
}

static xrt_result_t
gl_swapchain_barrier_image(struct xrt_swapchain *xsc,
                           enum xrt_barrier_direction direction,
                           uint32_t index)
{
	(void)xsc;
	(void)direction;
	(void)index;
	return XRT_SUCCESS;
}

static xrt_result_t
gl_swapchain_inc_image_use(struct xrt_swapchain *xsc, uint32_t index)
{
	(void)xsc;
	(void)index;
	return XRT_SUCCESS;
}

static xrt_result_t
gl_swapchain_dec_image_use(struct xrt_swapchain *xsc, uint32_t index)
{
	(void)xsc;
	(void)index;
	return XRT_SUCCESS;
}


/*
 *
 * Compositor functions
 *
 */

static xrt_result_t
gl_compositor_get_swapchain_create_properties(struct xrt_compositor *xc,
                                               const struct xrt_swapchain_create_info *info,
                                               struct xrt_swapchain_create_properties *xsccp)
{
	// Must agree with what gl_compositor_create_swapchain actually allocates:
	// one image for a static swapchain, triple buffering otherwise (#1513).
	xsccp->image_count = comp_swapchain_image_count(info->create, 3);
	xsccp->extra_bits = (enum xrt_swapchain_usage_bits)0;
	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_create_swapchain(struct xrt_compositor *xc,
                                const struct xrt_swapchain_create_info *info,
                                struct xrt_swapchain **out_xsc)
{
	struct comp_gl_compositor *c = gl_comp(xc);

	/*
	 * #885 root cause: this claim of the compositor context was UNLOCKED and
	 * UNCHECKED. A WGL context can be current on one thread at a time, and the
	 * #868 repaint thread claims c->hglrc every tick — zones apps create their
	 * zone/strip swapchains seconds into the session, so on a coin-flip of
	 * launches a create landed while the repaint held the context, the
	 * wglMakeCurrent below failed SILENTLY, and the swapchain textures were
	 * created on whatever context was current on the app thread — invisible to
	 * the compositor forever (that zone weaves black from the first frame).
	 * Serialize with the repaint via c->mutex (the repaint holds it across its
	 * claim..release) and check the claim.
	 */
	os_mutex_lock(&c->mutex);

	// Ensure compositor's GL context is current for texture creation
#ifdef XRT_OS_WINDOWS
	HDC prev_hdc = wglGetCurrentDC();
	HGLRC prev_hglrc = wglGetCurrentContext();
	if (!wglMakeCurrent(c->hdc, c->hglrc)) {
		os_mutex_unlock(&c->mutex);
		U_LOG_W("create_swapchain: wglMakeCurrent(compositor ctx) FAILED (err=%lu) — "
		        "refusing to create swapchain textures on the wrong context",
		        (unsigned long)GetLastError());
		return XRT_ERROR_ALLOCATION;
	}
#elif defined(__APPLE__)
	CGLContextObj prev_cgl_ctx = CGLGetCurrentContext();
	comp_gl_window_macos_make_current(c->macos_window);
#endif

	// One image for a static swapchain, triple buffering otherwise (#1513).
	// Same helper gl_compositor_get_swapchain_create_properties uses, so the
	// advertised count and the allocated one cannot drift.
	uint32_t image_count = comp_swapchain_image_count(info->create, 3);

	struct comp_gl_swapchain *sc = U_TYPED_CALLOC(struct comp_gl_swapchain);
	sc->image_count = image_count;
	sc->info = *info;
	comp_swapchain_ring_init(&sc->ring, image_count);

	// Create GL textures. Layered (arraySize>1) swapchains allocate a
	// GL_TEXTURE_2D_ARRAY with `array_size` slices — under single-pass-instanced
	// the app renders the two eyes into slices 0/1 of one array texture and
	// submits them as two projection views with imageArrayIndex 0/1. Non-layered
	// swapchains keep the GL_TEXTURE_2D path unchanged.
	GLenum internal_format = xrt_format_to_gl_internal(info->format);
	GLenum pixel_format, pixel_type;
	gl_alloc_pixel_format(internal_format, &pixel_format, &pixel_type);
	uint32_t array_size = info->array_size > 0 ? info->array_size : 1;
	sc->target = array_size > 1 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
	glGenTextures(image_count, sc->textures);

	for (uint32_t i = 0; i < image_count; i++) {
		glBindTexture(sc->target, sc->textures[i]);
		if (sc->target == GL_TEXTURE_2D_ARRAY) {
			glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, internal_format,
			             info->width, info->height, array_size, 0,
			             pixel_format, pixel_type, NULL);
		} else {
			glTexImage2D(GL_TEXTURE_2D, 0, internal_format,
			             info->width, info->height, 0,
			             pixel_format, pixel_type, NULL);
		}
		glTexParameteri(sc->target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(sc->target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(sc->target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(sc->target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

		// #1589: the sample-time sRGB decode is NOT pinned here any more.
		// Whether a sampler decodes is a property of the PATH about to read
		// this image, not of the image (ADR-021 §6) — the fast path hands
		// the app's bytes on unchanged and must not decode, the compose path
		// writes them through a target that encodes and must. Every read site
		// states its own answer through gl_bind_layer_source(); this used to
		// state one of them here, for every path, forever.

		// Store GL texture name in the swapchain_gl images array
		// (this is what the state tracker reads via xrt_swapchain_gl)
		sc->base.images[i] = sc->textures[i];
	}
	glBindTexture(sc->target, 0);

	// Set up vtable
	sc->base.base.destroy = gl_swapchain_destroy;
	sc->base.base.acquire_image = gl_swapchain_acquire_image;
	sc->base.base.wait_image = gl_swapchain_wait_image;
	sc->base.base.release_image = gl_swapchain_release_image;
	sc->base.base.barrier_image = gl_swapchain_barrier_image;
	sc->base.base.inc_image_use = gl_swapchain_inc_image_use;
	sc->base.base.dec_image_use = gl_swapchain_dec_image_use;
	sc->base.base.image_count = image_count;
	sc->base.base.reference.count = 1;

	*out_xsc = &sc->base.base;

	/*
	 * #1589: state the COLOUR CONTRACT this format implies, once per
	 * swapchain, because GL is the one API where an app can silently break it.
	 *
	 * In D3D and Vulkan an `_SRGB` render target view encodes on write
	 * unconditionally, so an app CANNOT leave scene-linear values in an sRGB
	 * swapchain. In GL the encode is opt-in — `glEnable(GL_FRAMEBUFFER_SRGB)`
	 * — so an app that renders into a GL_SRGB8_ALPHA8 swapchain without
	 * enabling it stores linear values in a swapchain whose format declares
	 * them display-referred. The runtime believes the format (ADR-021 §6) and
	 * decodes, so that app's content lands a stop dark and looks exactly like
	 * a runtime bug. This line is the discriminator, with no rebuild.
	 */
	GLenum log_pix_format = GL_RGBA;
	GLenum log_pix_type = GL_UNSIGNED_BYTE;
	gl_alloc_pixel_format(internal_format, &log_pix_format, &log_pix_type);
	const bool log_is_depth = log_pix_format == GL_DEPTH_COMPONENT || log_pix_format == GL_DEPTH_STENCIL;
	U_LOG_W("Created GL swapchain: %ux%u, %u images, format 0x%x — %s",
	         info->width, info->height, image_count, (unsigned)info->format,
	         log_is_depth
	             ? "depth: allocated for the app, not composed (no XR_KHR_composition_layer_depth)"
	         : internal_format == GL_SRGB8_ALPHA8
	             ? "sRGB: the runtime reads these bytes as ENCODED and decodes them on sample. An app "
	               "RENDERING into this swapchain must glEnable(GL_FRAMEBUFFER_SRGB) (GL does not encode "
	               "otherwise) or it stores scene-linear values the runtime will read as display-referred"
	             : "linear: the runtime reads these bytes as scene-linear and encodes them on the way to "
	               "the atlas");

	// Restore previous GL context
#ifdef XRT_OS_WINDOWS
	gl_restore_caller_context("create_swapchain", prev_hdc, prev_hglrc);
#elif defined(__APPLE__)
	if (prev_cgl_ctx != NULL) {
		CGLSetCurrentContext(prev_cgl_ctx);
	}
#endif

	os_mutex_unlock(&c->mutex);

	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_begin_session(struct xrt_compositor *xc, const struct xrt_begin_session_info *info)
{
	(void)xc;
	(void)info;
	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_end_session(struct xrt_compositor *xc)
{
	(void)xc;
	return XRT_SUCCESS;
}

/*!
 * #3118 (ADR-047 Amendment 9): under the hub, the period the hub follows from
 * the screen its chain presents on; 0 off the hub or before it first differs
 * from the create value (the caller keeps its own reading). Takes
 * dp_swap_mutex: the app's wait thread and the repaint thread call it while a
 * commit on another thread may retire (free) the hub.
 */
static uint64_t
gl_hub_period_ns(struct comp_gl_compositor *c)
{
#ifdef XRT_GL_HUB
	if (!c->hub.engaged) {
		return 0;
	}
	os_mutex_lock(&c->dp_swap_mutex); // hub.split's lifetime
	const uint64_t ns =
	    (c->hub.active && c->hub.split != NULL) ? comp_hub_d3d11_get_frame_period_ns(c->hub.split) : 0;
	os_mutex_unlock(&c->dp_swap_mutex);
	return ns;
#else
	(void)c;
	return 0;
#endif
}

static xrt_result_t
gl_compositor_predict_frame(struct xrt_compositor *xc,
                             int64_t *out_frame_id,
                             int64_t *out_wake_time_ns,
                             int64_t *out_predicted_gpu_time_ns,
                             int64_t *out_predicted_display_time_ns,
                             int64_t *out_predicted_display_period_ns)
{
#ifdef XRT_OS_WINDOWS
	// Check if self-owned window was closed
	{
		struct comp_gl_compositor *c = gl_comp(xc);
		if (c->owns_window && c->own_window != NULL &&
		    !comp_d3d11_window_is_valid(c->own_window)) {
			// #999: graceful exit request, not a lost session.
			U_LOG_I("Window closed - requesting session exit");
			return XRT_ERROR_COMPOSITOR_WINDOW_CLOSED;
		}
#ifdef XRT_GL_HUB
		// The hub's output device was removed/reset: report the session
		// lost instead of committing frames that can never present.
		if (c->hub.engaged) {
			os_mutex_lock(&c->dp_swap_mutex); // hub.split's lifetime
			const bool lost = c->hub.split != NULL && comp_hub_d3d11_is_device_lost(c->hub.split);
			os_mutex_unlock(&c->dp_swap_mutex);
			if (lost) {
				return XRT_ERROR_COMPOSITOR_DEVICE_LOST;
			}
		}
#endif
	}
#endif

	int64_t now_ns = (int64_t)os_monotonic_get_ns();
	// Panel period, not a 60 Hz constant (a 165 Hz display is 6.06 ms).
	// Cached: EnumDisplaySettings is a syscall and this runs per frame.
	int64_t period_ns = (int64_t)(1000000000.0 / 60.0);
#ifdef XRT_OS_WINDOWS
	{
		static float cached_hz = 0.0f;
		if (cached_hz == 0.0f) {
			const float hz = comp_display_refresh_hz_win(gl_comp(xc)->hwnd);
			cached_hz = (hz > 0.0f) ? hz : 60.0f;
			U_LOG_W("Display refresh rate: %.2f Hz (frame period %.2f ms)", cached_hz,
			        1000.0 / cached_hz);
		}
		period_ns = (int64_t)(1000000000.0 / cached_hz);
		// #3118: under the hub, the screen its chain presents on.
		const uint64_t hub_ns = gl_hub_period_ns(gl_comp(xc));
		if (hub_ns != 0) {
			period_ns = (int64_t)hub_ns;
		}
	}
#endif

	static int64_t frame_id = 0;
	*out_frame_id = ++frame_id;
	*out_wake_time_ns = now_ns;
	*out_predicted_gpu_time_ns = now_ns + period_ns / 2;
	*out_predicted_display_time_ns = now_ns + period_ns;
#ifdef XRT_GL_HUB
	{
		/*
		 * #2317 P3: under the hub the frame reaches the panel through the hub's
		 * DXGI chain, so the prediction is its target's measured
		 * wait_frame -> scanout lookahead (#867), as for every hub route, with
		 * the D3D11 tier's monotonic clamp. Off the hub: unchanged.
		 */
		struct comp_gl_compositor *c = gl_comp(xc);
		const bool hub_on = c->hub.engaged;
		if (hub_on) {
			os_mutex_lock(&c->mutex);
		}
		if (hub_on && c->hub.active) {
			const uint64_t measured = comp_hub_d3d11_get_predicted_lookahead_ns(c->hub.split);
			*out_predicted_display_time_ns = now_ns + (measured != 0 ? (int64_t)measured : period_ns * 2);
			comp_hub_d3d11_mark_wait_frame(c->hub.split);
			comp_hub_d3d11_set_app_paced(c->hub.split, c->repaint.partition.next_release_ns != 0);
			if (*out_predicted_display_time_ns <= (int64_t)c->hub.last_display_time_ns) {
				*out_predicted_display_time_ns = (int64_t)c->hub.last_display_time_ns + 1;
			}
			c->hub.last_display_time_ns = (uint64_t)*out_predicted_display_time_ns;
		}
		if (hub_on) {
			os_mutex_unlock(&c->mutex);
		}
	}
#endif
	// #1257 partition: panel period on purpose — reporting D x period made
	// apps pace themselves on top of the throttle (double pacing); pacing
	// lives in the throttle alone.
	*out_predicted_display_period_ns = period_ns;

	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_mark_frame(struct xrt_compositor *xc,
                          int64_t frame_id,
                          enum xrt_compositor_frame_point point,
                          int64_t when_ns)
{
	(void)xc;
	(void)frame_id;
	(void)point;
	(void)when_ns;
	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_wait_frame(struct xrt_compositor *xc,
                          int64_t *out_frame_id,
                          int64_t *out_predicted_display_time,
                          int64_t *out_predicted_display_period)
{
	// #1257 partition: block until the app's next slot BEFORE anything else
	// — the repaint loop keeps weaving the other slots underneath this
	// sleep. Only here, never in predict_frame (wait_frame carries the
	// blocking semantic). No-op unless DXR_APP_FRAME_DIVISOR >= 2.
	{
		struct comp_gl_compositor *c = gl_comp(xc);
		int64_t period_ns = (int64_t)(1000000000.0 / 60.0);
#ifdef XRT_OS_WINDOWS
		const float hz = comp_display_refresh_hz_win(c->hwnd);
		if (hz > 1.0f) {
			period_ns = (int64_t)(1000000000.0 / hz);
		}
		const uint64_t hub_ns = gl_hub_period_ns(c);
		if (hub_ns != 0) {
			period_ns = (int64_t)hub_ns; // #3118: the hub's followed period
		}
#endif
		// This in-process tier is UNSUPPORTED (see u_app_partition.h) —
		// the throttle refuses cleanly unless the bring-up override is set.
		u_app_partition_throttle(&c->repaint.partition, (uint64_t)period_ns,
		                         /*tier_supported=*/gl_hub_active(c));
	}

	int64_t wake, gpu_time;
	return gl_compositor_predict_frame(xc, out_frame_id, &wake, &gpu_time,
	                                    out_predicted_display_time,
	                                    out_predicted_display_period);
}

static xrt_result_t
gl_compositor_begin_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	(void)xc;
	(void)frame_id;
	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_discard_frame(struct xrt_compositor *xc, int64_t frame_id)
{
	(void)xc;
	(void)frame_id;
	return XRT_SUCCESS;
}


/*
 *
 * Layer functions
 *
 */

static xrt_result_t
gl_compositor_layer_begin(struct xrt_compositor *xc, const struct xrt_layer_frame_data *data)
{
	struct comp_gl_compositor *c = gl_comp(xc);

	// #868: the app's submission window opens here and closes in layer_commit.
	// The lock does not span it, so without this a repaint could win the lock
	// partway through the app filling layer_accum and replay a half-written frame.
	c->repaint.app_frame_in_progress = true;

	comp_layer_accum_begin(&c->layer_accum, data);
	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_layer_projection(struct xrt_compositor *xc,
                                struct xrt_device *xdev,
                                struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                const struct xrt_layer_data *data)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	comp_layer_accum_projection(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_layer_projection_depth(struct xrt_compositor *xc,
                                      struct xrt_device *xdev,
                                      struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                                      struct xrt_swapchain *d_xsc[XRT_MAX_VIEWS],
                                      const struct xrt_layer_data *data)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	comp_layer_accum_projection_depth(&c->layer_accum, xsc, d_xsc, data);
	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_layer_quad(struct xrt_compositor *xc,
                          struct xrt_device *xdev,
                          struct xrt_swapchain *xsc,
                          const struct xrt_layer_data *data)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	comp_layer_accum_quad(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

/*!
 * KHR cube / cylinder / equirect(1,2) layers (#1544).
 *
 * The GL lane advertises the KHR layer extensions instance-wide: this build
 * ships XR_KHR_composition_layer_cylinder and _equirect2 (their
 * XRT_FEATURE_OPENXR_LAYER_* options default ON; the cube and equirect1 ones
 * default OFF but are plain CMake switches). A NULL slot here is therefore not
 * "unsupported" — it is a call through a null function pointer inside
 * xrEndFrame. A NULL slot must fail the layer, not the process; all four are
 * wired so no build configuration can put the crash back.
 *
 * Accumulate-only for cube / cylinder / equirect1, exactly like
 * d3d11/d3d12/vk_native: the GL render path draws
 * PROJECTION/PROJECTION_DEPTH/ZONE_3D/LOCAL_2D/WINDOW_SPACE, plus QUAD (#1581)
 * and EQUIRECT2 (#1602), so these three shapes are accumulated and never drawn
 * — the same net behaviour as the d3d11 renderer, which logs once and breaks
 * out of its layer switch.
 *
 * gl_compositor_layer_equirect2() below is therefore NOT one of them any more:
 * it accumulates a layer the loop goes on to draw, so it logs nothing.
 */
static xrt_result_t
gl_compositor_layer_cube(struct xrt_compositor *xc,
                         struct xrt_device *xdev,
                         struct xrt_swapchain *xsc,
                         const struct xrt_layer_data *data)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	static bool noted = false;
	if (!noted) {
		U_LOG_I("GL compositor: cube layers are accepted but not drawn (#1544)");
		noted = true;
	}
	comp_layer_accum_cube(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_layer_cylinder(struct xrt_compositor *xc,
                             struct xrt_device *xdev,
                             struct xrt_swapchain *xsc,
                             const struct xrt_layer_data *data)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	static bool noted = false;
	if (!noted) {
		U_LOG_I("GL compositor: cylinder layers are accepted but not drawn (#1544)");
		noted = true;
	}
	comp_layer_accum_cylinder(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_layer_equirect1(struct xrt_compositor *xc,
                              struct xrt_device *xdev,
                              struct xrt_swapchain *xsc,
                              const struct xrt_layer_data *data)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	static bool noted = false;
	if (!noted) {
		U_LOG_I("GL compositor: equirect1 layers are accepted but not drawn (#1544)");
		noted = true;
	}
	comp_layer_accum_equirect1(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_layer_equirect2(struct xrt_compositor *xc,
                              struct xrt_device *xdev,
                              struct xrt_swapchain *xsc,
                              const struct xrt_layer_data *data)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	// #1602: DRAWN on this backend — gl_render_equirect2_layer(), in the same
	// submission-ordered loop as the projection blits. No "accepted but not
	// drawn" note: the frame's first actual draw logs once instead.
	comp_layer_accum_equirect2(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

static xrt_result_t
gl_compositor_layer_window_space(struct xrt_compositor *xc,
                                  struct xrt_device *xdev,
                                  struct xrt_swapchain *xsc,
                                  const struct xrt_layer_data *data)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	comp_layer_accum_window_space(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

/*!
 * Local-2D layer (XR_DXR_local_3d_zone v3, #439 Phase 3) — accumulate only;
 * the GL consumer is a Windows follow-up leg
 * (docs/roadmap/unified-2d-3d-phase3-impl.md §7).
 */
static xrt_result_t
gl_compositor_layer_local_2d(struct xrt_compositor *xc,
                             struct xrt_device *xdev,
                             struct xrt_swapchain *xsc,
                             const struct xrt_layer_data *data)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	comp_layer_accum_local_2d(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}

/*!
 * 3D display zone layer (XR_DXR_display_zones, ADR-027) — multi-swapchain
 * accumulate like projection; consumed by the zones-frame branch of
 * layer_commit (zone rect scaled into the window-spanning atlas tile).
 */
static xrt_result_t
gl_compositor_layer_zone_3d(struct xrt_compositor *xc,
                            struct xrt_device *xdev,
                            struct xrt_swapchain *xsc[XRT_MAX_VIEWS],
                            const struct xrt_layer_data *data)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	comp_layer_accum_zone_3d(&c->layer_accum, xsc, data);
	return XRT_SUCCESS;
}


/*
 *
 * HUD overlay (shared u_hud system, cross-platform)
 *
 */

static void
gl_compositor_render_hud(struct comp_gl_compositor *c, float dt, uint32_t win_w, uint32_t win_h)
{
	if (c->hud == NULL || !u_hud_is_visible()) {
		return;
	}

	// Smooth frame time (every frame for accuracy)
	float dt_ms = dt * 1000.0f;
	if (dt_ms > 0.0f) {
		c->smoothed_frame_time_ms = c->smoothed_frame_time_ms * 0.9f + dt_ms * 0.1f;
	}
	float fps = (c->smoothed_frame_time_ms > 0.0f) ? (1000.0f / c->smoothed_frame_time_ms) : 0.0f;

	// Display dimensions from sys_info
	float disp_w_mm = 0, disp_h_mm = 0;
	float nom_x = 0, nom_y = 0, nom_z = 600.0f;
	if (c->sys_info_set) {
		disp_w_mm = c->sys_info.display_width_m * 1000.0f;
		disp_h_mm = c->sys_info.display_height_m * 1000.0f;
		nom_y = c->sys_info.nominal_viewer_y_m * 1000.0f;
		nom_z = c->sys_info.nominal_viewer_z_m * 1000.0f;
	}

	// Eye positions from display processor (fallback to nominal stereo)
	struct xrt_eye_positions eye_pos = {0};
	bool have_eyes = false;
	if (c->display_processor != NULL) {
		have_eyes = xrt_display_processor_gl_get_predicted_eye_positions(
		    c->display_processor, &eye_pos) && eye_pos.valid;
	}
	{
		static int hud_eye_log = 0;
		if (hud_eye_log < 5) {
			U_LOG_W("EYE-HUD[%d]: have=%d e0=(%.4f,%.4f,%.4f) e1=(%.4f,%.4f,%.4f)",
			        hud_eye_log, have_eyes,
			        eye_pos.eyes[0].x, eye_pos.eyes[0].y, eye_pos.eyes[0].z,
			        eye_pos.eyes[1].x, eye_pos.eyes[1].y, eye_pos.eyes[1].z);
			hud_eye_log++;
		}
	}
	if (!have_eyes) {
		eye_pos.count = 2;
		eye_pos.eyes[0] = xrt_eye_position{-0.032f, nom_y / 1000.0f, nom_z / 1000.0f};
		eye_pos.eyes[1] = xrt_eye_position{ 0.032f, nom_y / 1000.0f, nom_z / 1000.0f};
	}

	// Fill HUD data
	struct u_hud_data data = {0};
	data.device_name = (c->xdev != NULL) ? c->xdev->str : "Unknown";
	data.fps = fps;
	data.frame_time_ms = c->smoothed_frame_time_ms;
	data.mode_3d = c->hardware_display_3d;
	if (c->xdev != NULL && c->xdev->hmd != NULL) {
		uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
		if (idx < c->xdev->rendering_mode_count) {
			data.rendering_mode_name = c->xdev->rendering_modes[idx].mode_name;
		}
	}
	data.render_width = c->view_width;
	data.render_height = c->view_height;
	if (c->xdev != NULL && c->xdev->rendering_mode_count > 0) {
		u_tiling_compute_system_atlas(c->xdev->rendering_modes,
		                              u_device_rendering_modes_envelope_count(c->xdev), &data.swapchain_width,
		                              &data.swapchain_height);
	}
	data.window_width = win_w;
	data.window_height = win_h;
	data.display_width_mm = disp_w_mm;
	data.display_height_mm = disp_h_mm;
	data.nominal_x = nom_x;
	data.nominal_y = nom_y;
	data.nominal_z = nom_z;
	data.eye_count = eye_pos.count;
	for (uint32_t e = 0; e < eye_pos.count && e < 8; e++) {
		data.eyes[e].x = eye_pos.eyes[e].x * 1000.0f;
		data.eyes[e].y = eye_pos.eyes[e].y * 1000.0f;
		data.eyes[e].z = eye_pos.eyes[e].z * 1000.0f;
	}
	data.eye_tracking_active = eye_pos.is_tracking;

#ifdef XRT_BUILD_DRIVER_QWERTY
	if (c->xsysd != NULL) {
		struct xrt_pose qwerty_pose;
		if (qwerty_get_hmd_pose(c->xsysd->xdevs, c->xsysd->xdev_count, &qwerty_pose)) {
			data.vdisp_x = qwerty_pose.position.x;
			data.vdisp_y = qwerty_pose.position.y;
			data.vdisp_z = qwerty_pose.position.z;
			struct xrt_vec3 fwd_in = {0, 0, -1};
			struct xrt_vec3 fwd_out;
			math_quat_rotate_vec3(&qwerty_pose.orientation, &fwd_in, &fwd_out);
			data.forward_x = fwd_out.x;
			data.forward_y = fwd_out.y;
			data.forward_z = fwd_out.z;
		}

		struct qwerty_view_state ss;
		if (qwerty_get_view_state(c->xsysd->xdevs, c->xsysd->xdev_count, &ss)) {
			data.camera_mode = ss.camera_mode;
			data.ipd_factor = ss.ipd_factor;
			data.parallax_factor = ss.parallax_factor;
			data.inv_convergence_distance = ss.inv_convergence_distance;
			data.half_tan_vfov = ss.half_tan_vfov;
			data.m2v = ss.m2v;
			data.virtual_display_height = ss.virtual_display_height;
			data.perspective_factor = ss.perspective_factor;
			data.nominal_viewer_z = ss.nominal_viewer_z;
			data.screen_height_m = ss.screen_height_m;
		}
	}
#endif

	bool dirty = u_hud_update(c->hud, &data);

	// Lazy-create GL texture
	if (c->hud_texture == 0) {
		uint32_t hud_w = u_hud_get_width(c->hud);
		uint32_t hud_h = u_hud_get_height(c->hud);
		glGenTextures(1, &c->hud_texture);
		glBindTexture(GL_TEXTURE_2D, c->hud_texture);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, hud_w, hud_h, 0,
		             GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glBindTexture(GL_TEXTURE_2D, 0);
		dirty = true;
	}

	// Upload pixels if changed
	if (dirty) {
		uint32_t hud_w = u_hud_get_width(c->hud);
		uint32_t hud_h = u_hud_get_height(c->hud);
		glBindTexture(GL_TEXTURE_2D, c->hud_texture);
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, hud_w, hud_h,
		                GL_RGBA, GL_UNSIGNED_BYTE, u_hud_get_pixels(c->hud));
		glBindTexture(GL_TEXTURE_2D, 0);
	}

	// Blit HUD to bottom-left of screen with alpha blending.
	// Scale down if HUD would exceed 50% of window width.
	uint32_t hud_w = u_hud_get_width(c->hud);
	uint32_t hud_h = u_hud_get_height(c->hud);
	uint32_t margin = 10;
	float scale = 1.0f;
	float max_frac = 0.5f;
	if (hud_w > (uint32_t)(win_w * max_frac)) {
		scale = (win_w * max_frac) / (float)hud_w;
	}
	uint32_t draw_w = (uint32_t)(hud_w * scale);
	uint32_t draw_h = (uint32_t)(hud_h * scale);

	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

	glUseProgram(c->program_blit);
	glBindVertexArray(c->vao_empty);
	glViewport(margin, margin, draw_w, draw_h);

	GLint loc_rect = glGetUniformLocation(c->program_blit, "u_src_rect");
	glUniform4f(loc_rect, 0.0f, 0.0f, 1.0f, 1.0f);
	GLint loc_flip = glGetUniformLocation(c->program_blit, "u_flip_y");
	glUniform1f(loc_flip, 1.0f); // Flip Y: u_hud is top-down, GL is bottom-up

	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, c->hud_texture);
	GLint loc_tex = glGetUniformLocation(c->program_blit, "u_texture");
	glUniform1i(loc_tex, 0);

	glDrawArrays(GL_TRIANGLES, 0, 3);

	glDisable(GL_BLEND);
}


/*
 *
 * Crop atlas to content dims and pass to display processor
 *
 */

// #491 part 3 — defined below near the composite; called here pre-weave.
static GLuint
gl_flatten_backdrop_2d(struct comp_gl_compositor *c, uint32_t dst_w, uint32_t dst_h, uint32_t *out_w,
                       uint32_t *out_h);

#ifdef XRT_OS_WINDOWS
/*!
 * ADR-047 Amendment 10: does this session follow the window's screen for its
 * view size and 3D mode? Not for a legacy app (its size is the compromise:
 * the head device's table stands and every segment keeps the session grid).
 */
static bool
gl_view_size_on(const struct comp_gl_compositor *c)
{
	return c->segments != NULL && !c->legacy_app_tile_scaling && c->xdev != NULL && c->xdev->hmd != NULL;
}

#endif

/*!
 * Crop the valid content region from the (potentially oversized) atlas texture
 * and pass it to the display processor. If the atlas exactly matches the
 * content dimensions, the atlas is passed directly (no copy).
 *
 * @param c           GL compositor
 * @param atlas_tex   Source atlas texture (may be oversized)
 * @param output_w    Output surface width (window, shared texture, IOSurface)
 * @param output_h    Output surface height
 */
static void
gl_crop_and_process_dp(
    struct comp_gl_compositor *c, GLuint atlas_tex, uint32_t output_w, uint32_t output_h, bool seg_split)
{
	// Snapshot the caller's draw FBO — the DP must weave into whatever target
	// the caller bound (window FBO 0, the shared-texture FBO, or the DComp
	// transit FBO on the transparent path), NOT an assumed FBO 0. The crop and
	// backdrop-flatten blits below bind their own FBOs, so we restore this one
	// before process_atlas.
	GLint caller_draw_fbo = 0;
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &caller_draw_fbo);

	// #491 part 3 — flatten the 2D-under layers PRE-weave and hand them to the DP
	// (it composites `backdrop over captured-desktop` under the 3D). 0 ⟹ no
	// under-layers (DP clears its backdrop). Covers the plain present, the
	// shared-texture/IOSurface paths, and the under-only fallback from the masked
	// composite. The flatten binds its own FBO, so snapshot/restore the caller's
	// draw FBO (the shared-texture path binds c->fbo before calling) so the DP
	// weaves into the intended target.
	{
		GLint prev_draw_fbo = 0;
		glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &prev_draw_fbo);
		uint32_t bd_w = 0, bd_h = 0;
		GLuint bd_tex = gl_flatten_backdrop_2d(c, output_w, output_h, &bd_w, &bd_h);
		xrt_display_processor_gl_set_background_2d(c->display_processor, bd_tex, bd_w, bd_h);
		glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_draw_fbo);
	}

	// #542: the DP gets the frame's EFFECTIVE content layout — the grid the
	// blit passes actually painted (== the mode layout for matched
	// submissions) — not the mode layout.
	uint32_t eff_cols = c->eff_cols > 0 ? c->eff_cols : c->tile_columns;
	uint32_t eff_rows = c->eff_rows > 0 ? c->eff_rows : c->tile_rows;
	uint32_t eff_tile_w = c->eff_tile_w > 0 ? c->eff_tile_w : c->view_width;
	uint32_t eff_tile_h = c->eff_tile_h > 0 ? c->eff_tile_h : c->view_height;
	uint32_t content_w = eff_cols * eff_tile_w;
	uint32_t content_h = eff_rows * eff_tile_h;

	GLuint dp_tex = atlas_tex;

	// Multi-screen M6: the segment path crops per segment from the atlas
	// itself (below), so the whole-content crop would be wasted work.
	if (!seg_split && (content_w != c->atlas_tex_width || content_h != c->atlas_tex_height)) {
		// Content is smaller than atlas — need to crop.
		// Lazily (re)create intermediate texture at content dims.
		if (c->dp_input_width != content_w || c->dp_input_height != content_h) {
			if (c->dp_input_texture != 0) {
				glDeleteTextures(1, &c->dp_input_texture);
			}
			glGenTextures(1, &c->dp_input_texture);
			glBindTexture(GL_TEXTURE_2D, c->dp_input_texture);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
			             content_w, content_h, 0,
			             GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glBindTexture(GL_TEXTURE_2D, 0);
			c->dp_input_width = content_w;
			c->dp_input_height = content_h;
			U_LOG_I("GL crop: created DP input texture %ux%u (atlas %ux%u)",
			        content_w, content_h, c->atlas_tex_width, c->atlas_tex_height);
		}

		// Blit content region from atlas into intermediate texture
		glBindFramebuffer(GL_READ_FRAMEBUFFER, c->fbo);
		glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		                        GL_TEXTURE_2D, atlas_tex, 0);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, c->dp_crop_fbo);
		glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		                        GL_TEXTURE_2D, c->dp_input_texture, 0);

		glBlitFramebuffer(
		    0, 0, content_w, content_h,   // src rect (content region)
		    0, 0, content_w, content_h,   // dst rect (same size)
		    GL_COLOR_BUFFER_BIT, GL_NEAREST);

		// Restore FBO state — DRAW back to the caller's target (not FBO 0), so
		// the weave below lands where the caller intended.
		glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)caller_draw_fbo);

		dp_tex = c->dp_input_texture;
	}

	// Late-weave (DXR_LATE_WEAVE=1): GL has no DXGI frame statistics or
	// present_wait, so pace on DWM's composition pass instead — DwmFlush
	// blocks until the next compose, putting the weave near the top of the
	// refresh interval. Coarser than the D3D/VK scanout pacing but the same
	// direction; GL is the least-used weave path (cube + legacy apps).
#ifdef XRT_OS_WINDOWS
	{
		static int late_weave = -1;
		if (late_weave < 0) {
			// Default ON (opt-out DXR_LATE_WEAVE=0), matching the
			// D3D11/D3D12/VK compositors. Via u_setting so the
			// Dashboard can set it (perf-settings Phase 2B).
			char lw_buf[16];
			const char *e = u_setting_get_raw("DXR_LATE_WEAVE", lw_buf, sizeof(lw_buf), NULL);
			late_weave = (e != NULL && e[0] == '0') ? 0 : 1;
		}
		if (late_weave == 1) {
			DwmFlush();
		}
	}
#endif

#ifdef XRT_OS_WINDOWS
	if (seg_split && c->segments != NULL) {
		/*
		 * Multi-screen M6: the window spans screens — each segment is woven
		 * by its own screen's DP into the bound target (the caller's draw
		 * FBO: the window, or the DComp transit / readback FBO), with
		 * viewport + scissor = the segment. The atlas holds the canvas
		 * (= the window client area) at view resolution.
		 */
		struct comp_gl_segments_frame sf = {};
		sf.src_texture = atlas_tex;
		sf.view_width = eff_tile_w;
		sf.view_height = eff_tile_h;
		sf.tile_columns = eff_cols;
		sf.tile_rows = eff_rows;
		sf.src_format = GL_RGBA8;
		sf.target_fbo = (uint32_t)caller_draw_fbo;
		sf.target_width = output_w;
		sf.target_height = output_h;
		sf.canvas.x = 0;
		sf.canvas.y = 0;
		sf.canvas.w = output_w;
		sf.canvas.h = output_h;
		// #1883: crop each segment's views where this atlas painted them (the
		// routing it was located for), not at the seam of the live window.
		// The window path weaves only the atlas the repaint snapshot holds.
		sf.content = &c->repaint.seg_content;
		sf.transparent_background = c->transparent_background;
		sf.primary_dp = c->display_processor;
		// ADR-047 Amendment 10: each non-primary segment in its own screen's
		// entry for the app's slot.
		sf.screen_entries = gl_view_size_on(c);
		sf.active_slot =
		    (c->xdev != NULL && c->xdev->hmd != NULL) ? c->xdev->hmd->active_rendering_mode_index : 0;
		comp_gl_segments_record(c->segments, &sf);
		return;
	}
#endif

	// Pass (possibly cropped) texture to DP. Canvas params are always 0 — the
	// DP weaves the full client window (sub-rects are expressed as 3D zones now).
	glViewport(0, 0, output_w, output_h);
	xrt_display_processor_gl_process_atlas(
	    c->display_processor,
	    dp_tex,
	    eff_tile_w,
	    eff_tile_h,
	    eff_cols,
	    eff_rows,
	    GL_RGBA8,
	    output_w,
	    output_h,
	    0,
	    0,
	    0,
	    0);
}

#ifdef XRT_OS_WINDOWS
// GL→D3D shared-texture bridge. The runtime weaves into a WGL_NV_DX_interop2 GL
// render target, but the interop write-BACK into the D3D resource is unreliable
// on this stack (GL's view fills, the D3D surface stays empty). So mirror the
// no-interop DComp readback path: glReadPixels the woven (w×h) region of the
// currently-bound FBO and UpdateSubresource it into the app's shared texture.
// MUST be called while the interop FBO is still bound (GL owns the locked
// object). glReadPixels row 0 = GL bottom, uploaded to D3D row 0 (top) → the
// content is bottom-up in the shared texture; the app's present-blit V-flips.
static void
gl_shared_readback_upload(struct comp_gl_compositor *c, uint32_t w, uint32_t h)
{
	if (w == 0 || h == 0 || c->dx_shared_texture == NULL || c->dx_context == NULL) {
		return;
	}
	if (w > c->shared_width) w = c->shared_width;
	if (h > c->shared_height) h = c->shared_height;

	size_t need = (size_t)w * h * 4;
	if (c->shared_readback_cap < need || c->shared_readback_cpu == NULL) {
		free(c->shared_readback_cpu);
		c->shared_readback_cpu = (uint8_t *)malloc(need);
		c->shared_readback_cap = c->shared_readback_cpu != NULL ? need : 0;
	}
	if (c->shared_readback_cpu == NULL) {
		return;
	}

	glReadBuffer(GL_COLOR_ATTACHMENT0);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, c->shared_readback_cpu);

	// Upload into the top-left w×h sub-rect of the shared texture. The app reads
	// that same sub-rect (and V-flips, since the rows are GL bottom-up).
	D3D11_BOX box = {0, 0, 0, w, h, 1};
	c->dx_context->UpdateSubresource(c->dx_shared_texture, 0, &box, c->shared_readback_cpu,
	                                 (UINT)(w * 4), 0);
	// Flush so the app's separate present device sees the upload this frame.
	c->dx_context->Flush();
}
#endif


/*
 *
 * #439 Phase 3 — Local2D / masked 2D-over-3D composite (GL leg).
 *
 * Parity with the D3D11/D3D12/VK/Metal legs: final = M*weave + (1-M)*twod, a
 * hard-mask composite (the translucent redesign is #491). The GL Leia DP weaves
 * into a bound framebuffer, so when the consumer is active we redirect the
 * weave into a texture (weave_tex), flatten the Local2D layers into
 * local2d_scratch, rasterize/sample the mask, then lerp the three into the
 * window. GL framebuffers are bottom-left origin; the mask raster + the flatten
 * both flip Y from the app's top-left window pixels so they align with the
 * weave when the composite samples all three 1:1.
 *
 */

// (Re)allocate an RGBA8 color texture + its FBO at w×h (no-op if matching).
static bool
gl_ensure_color_tex_fbo(GLuint *tex, GLuint *fbo, uint32_t *cur_w, uint32_t *cur_h, uint32_t w, uint32_t h)
{
	if (*tex != 0 && *cur_w == w && *cur_h == h) {
		return true;
	}
	if (*tex != 0) {
		glDeleteTextures(1, tex);
		*tex = 0;
	}
	if (*fbo == 0) {
		glGenFramebuffers(1, fbo);
	}
	glGenTextures(1, tex);
	glBindTexture(GL_TEXTURE_2D, *tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(GL_TEXTURE_2D, 0);
	glBindFramebuffer(GL_FRAMEBUFFER, *fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	*cur_w = w;
	*cur_h = h;
	return true;
}

/*!
 * #1589/#1610 — build (or rebuild) the private compose target to match the
 * atlas.
 *
 * A GL_SRGB8_ALPHA8 texture of the atlas's size: painted with
 * GL_FRAMEBUFFER_SRGB on, the fixed-function blender therefore works in LINEAR
 * and the sRGB OETF is applied exactly once, on write, by the hardware. There
 * is deliberately no gamma arithmetic in any compose shader — it would
 * double-apply the moment the target encodes, and ADR-021 §2 wants no transfer
 * function in runtime shader code at all.
 *
 * Returns false when the frame must stay on the legacy path: no atlas yet, no
 * `glCopyImageSubData` (the publish below is the only same-family copy GL
 * offers, and it is GL 4.3 / ARB_copy_image — an Apple 4.1 context has
 * neither), or an allocation that did not come out framebuffer-complete. Every
 * one of those is a "keep doing what we did before", never a hard error — a
 * slightly wrong colour beats not drawing — and each logs once.
 */
static bool
gl_ensure_compose_target(struct comp_gl_compositor *c)
{
	if (c->atlas_texture == 0 || c->atlas_tex_width == 0 || c->atlas_tex_height == 0) {
		return false;
	}

	// The capability test, identical on every platform because the entry point
	// has one name here: GLAD leaves it NULL on a context below 4.3, and the
	// macOS shim leaves it NULL when the framework exports no such symbol.
	if (glCopyImageSubData == NULL) {
		// Without a same-family copy the composite could only reach the
		// atlas through a DRAW, which would re-apply the transfer
		// function and hand the display processor a double-encoded
		// atlas. Refusing is the honest answer.
		static bool warned_no_copy = false;
		if (!warned_no_copy) {
			warned_no_copy = true;
			U_LOG_W("Color (#1610) [gl]: glCopyImageSubData did not resolve (GL 4.3 / ARB_copy_image; "
			        "Apple's GL caps at 4.1) — composing in encoded space, as before #1610");
		}
		return false;
	}

	if (c->compose_texture != 0 && c->compose_width == c->atlas_tex_width &&
	    c->compose_height == c->atlas_tex_height) {
		return true;
	}

	// The atlas changed size, or this is the first composing frame.
	if (c->compose_texture != 0) {
		glDeleteTextures(1, &c->compose_texture);
		c->compose_texture = 0;
	}

	glGenTextures(1, &c->compose_texture);
	glBindTexture(GL_TEXTURE_2D, c->compose_texture);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, (GLsizei)c->atlas_tex_width, (GLsizei)c->atlas_tex_height, 0,
	             GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(GL_TEXTURE_2D, 0);

	// Prove it can actually be rendered into before any frame depends on it:
	// a driver that will not take GL_SRGB8_ALPHA8 as a colour attachment
	// would otherwise show up as an incomplete-FBO frame with no output.
	GLuint prev_fbo = 0;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, (GLint *)&prev_fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, c->fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->compose_texture, 0);
	const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	glBindFramebuffer(GL_FRAMEBUFFER, prev_fbo);
	if (status != GL_FRAMEBUFFER_COMPLETE) {
		U_LOG_W("Color (#1610) [gl]: compose target %ux%u is not framebuffer-complete (0x%x) — "
		        "composing in encoded space, as before #1610",
		        c->atlas_tex_width, c->atlas_tex_height, (unsigned)status);
		glDeleteTextures(1, &c->compose_texture);
		c->compose_texture = 0;
		return false;
	}

	c->compose_width = c->atlas_tex_width;
	c->compose_height = c->atlas_tex_height;

	// The line a hardware check greps to prove a frame LEFT the fast path.
	// One-off per (re)allocation — a lifecycle event, never per frame.
	U_LOG_W("Color (#1610) [gl]: compose target %ux%u storage=GL_SRGB8_ALPHA8 -> atlas=GL_RGBA8 "
	        "(same 32-bit RGBA class, published by glCopyImageSubData)",
	        c->compose_width, c->compose_height);
	return true;
}

/*!
 * #1610 — publish the composed result into the atlas.
 *
 * `glCopyImageSubData`, deliberately: GL_SRGB8_ALPHA8 and GL_RGBA8 are the same
 * compatibility class (32-bit RGBA, 8 bits per component), so this moves the
 * ENCODED bytes the sRGB attachment just wrote without touching them. A shader
 * blit here — or a `glBlitFramebuffer`, whose sRGB behaviour is
 * GL_FRAMEBUFFER_SRGB-dependent and has a history of driver disagreement —
 * would risk re-applying the transfer function and handing the display
 * processor a double-encoded atlas. Do not "optimise" it into a draw.
 *
 * The atlas resource, its format, everything that samples it and the ENCODED
 * the display processor latches are all untouched, so no caller — the
 * projection-only capture round trip in particular — has to learn about this
 * path.
 */
static void
gl_publish_compose_to_atlas(struct comp_gl_compositor *c)
{
	if (!c->compose_active || c->compose_texture == 0 || c->atlas_texture == 0) {
		return;
	}
	glCopyImageSubData(c->compose_texture, GL_TEXTURE_2D, 0, 0, 0, 0,  //
	                   c->atlas_texture, GL_TEXTURE_2D, 0, 0, 0, 0,    //
	                   (GLsizei)c->compose_width, (GLsizei)c->compose_height, 1);
}

// #439 Phase 3 — (re)rasterize the IMPLICIT R8 zone mask from the frame's
// Local2D rects: M=1 (keep weave) everywhere, M=0 (show 2D) inside each rect
// (the inverse of an authored set_rects mask). GL scissor clears = the analog
// of D3D11 ClearView-rects / VK vkCmdClearAttachments. Rects are window pixels
// (top-left); flip Y for the bottom-left GL framebuffer. Dirty-checked. Returns
// the mask texture, or 0 on failure.
static GLuint
gl_update_implicit_mask(struct comp_gl_compositor *c,
                        const struct xrt_rect *rects,
                        uint32_t rect_count,
                        uint32_t w,
                        uint32_t h)
{
	if (w == 0 || h == 0 || rect_count == 0) {
		return 0;
	}

	bool dirty = c->implicit_mask_tex == 0 || c->implicit_mask_w != w || c->implicit_mask_h != h ||
	             c->implicit_rect_count != rect_count;
	for (uint32_t i = 0; !dirty && i < rect_count; i++) {
		if (memcmp(&c->implicit_rects[i], &rects[i], sizeof(rects[i])) != 0) {
			dirty = true;
		}
	}
	if (!dirty) {
		return c->implicit_mask_tex;
	}

	if (c->implicit_mask_tex == 0 || c->implicit_mask_w != w || c->implicit_mask_h != h) {
		if (c->implicit_mask_tex != 0) {
			glDeleteTextures(1, &c->implicit_mask_tex);
			c->implicit_mask_tex = 0;
		}
		if (c->implicit_mask_fbo == 0) {
			glGenFramebuffers(1, &c->implicit_mask_fbo);
		}
		glGenTextures(1, &c->implicit_mask_tex);
		glBindTexture(GL_TEXTURE_2D, c->implicit_mask_tex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glBindTexture(GL_TEXTURE_2D, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, c->implicit_mask_fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->implicit_mask_tex, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		c->implicit_mask_w = w;
		c->implicit_mask_h = h;
	}

	glBindFramebuffer(GL_FRAMEBUFFER, c->implicit_mask_fbo);
	glViewport(0, 0, w, h);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(1.0f, 0.0f, 0.0f, 0.0f); // M=1 everywhere (keep weave)
	glClear(GL_COLOR_BUFFER_BIT);

	glEnable(GL_SCISSOR_TEST);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f); // M=0 inside the layer rects (show 2D)
	for (uint32_t i = 0; i < rect_count; i++) {
		int32_t left = rects[i].offset.w;
		int32_t top = rects[i].offset.h;
		int32_t rw = rects[i].extent.w;
		int32_t rh = rects[i].extent.h;
		if (rw <= 0 || rh <= 0) {
			continue;
		}
		if (left < 0) {
			rw += left;
			left = 0;
		}
		if (top < 0) {
			rh += top;
			top = 0;
		}
		if (left + rw > (int32_t)w) {
			rw = (int32_t)w - left;
		}
		if (top + rh > (int32_t)h) {
			rh = (int32_t)h - top;
		}
		if (rw <= 0 || rh <= 0) {
			continue;
		}
		// Flip Y: window top-left → GL bottom-left framebuffer.
		int32_t gl_y = (int32_t)h - (top + rh);
		glScissor(left, gl_y, rw, rh);
		glClear(GL_COLOR_BUFFER_BIT);
	}
	glDisable(GL_SCISSOR_TEST);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	memcpy(c->implicit_rects, rects, sizeof(rects[0]) * rect_count);
	c->implicit_rect_count = rect_count;
	U_LOG_W("implicit zone mask: %ux%u, %u Local2D rect(s)", w, h, rect_count);
	return c->implicit_mask_tex;
}

// XR_DXR_display_zones (ADR-027) — (re)rasterize the AUTO wish: union of the
// frame's zone rects, BINARY (#800/#801 — the wish is HARDWARE-only and
// hard-edged by default; the old implicit 16px ring feather leaked cosmetic
// fractional M into the published wish and vignetted the composite at window
// edges). M=1 inside every zone rect, 0 outside. The same texture is the
// MODE_ZONES composite's weave gate and the published wish when no explicit
// wish is staged; cosmetic feather (XrDisplayZoneFeatherDXR, #803) rasters
// into its own texture and never enters this one.
// Reuses the implicit-mask R8 texture (the implicit rule is inert in zones
// frames) and re-rasters every zones frame, VK-style — a handful of scissored
// clears — while invalidating the implicit rect cache so a later legacy frame
// re-rasters. Rects are window px (top-left); flip Y for the bottom-left GL
// framebuffer. Returns the mask texture, or 0 on failure.
static GLuint
gl_update_zone_wish_mask(struct comp_gl_compositor *c,
                         const struct xrt_rect *rects,
                         uint32_t rect_count,
                         uint32_t w,
                         uint32_t h)
{
	if (w == 0 || h == 0 || rect_count == 0) {
		return 0;
	}

	// (Re)allocate — same R8 texture + FBO block as gl_update_implicit_mask.
	if (c->implicit_mask_tex == 0 || c->implicit_mask_w != w || c->implicit_mask_h != h) {
		if (c->implicit_mask_tex != 0) {
			glDeleteTextures(1, &c->implicit_mask_tex);
			c->implicit_mask_tex = 0;
		}
		if (c->implicit_mask_fbo == 0) {
			glGenFramebuffers(1, &c->implicit_mask_fbo);
		}
		glGenTextures(1, &c->implicit_mask_tex);
		glBindTexture(GL_TEXTURE_2D, c->implicit_mask_tex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glBindTexture(GL_TEXTURE_2D, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, c->implicit_mask_fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->implicit_mask_tex, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		c->implicit_mask_w = w;
		c->implicit_mask_h = h;
	}

	// The wish raster replaces whatever the implicit rule cached.
	c->implicit_rect_count = 0;

	glBindFramebuffer(GL_FRAMEBUFFER, c->implicit_mask_fbo);
	glViewport(0, 0, w, h);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f); // no 3D wish anywhere
	glClear(GL_COLOR_BUFFER_BIT);

	glEnable(GL_SCISSOR_TEST);
	glClearColor(1.0f, 0.0f, 0.0f, 0.0f); // binary: M=1 across each zone rect
	for (uint32_t i = 0; i < rect_count; i++) {
		int32_t left = rects[i].offset.w;
		int32_t top = rects[i].offset.h;
		int32_t right = rects[i].offset.w + rects[i].extent.w;
		int32_t bottom = rects[i].offset.h + rects[i].extent.h;
		if (left < 0) {
			left = 0;
		}
		if (top < 0) {
			top = 0;
		}
		if (right > (int32_t)w) {
			right = (int32_t)w;
		}
		if (bottom > (int32_t)h) {
			bottom = (int32_t)h;
		}
		if (right <= left || bottom <= top) {
			continue;
		}
		// Flip Y: window top-left → GL bottom-left framebuffer.
		int32_t gl_y = (int32_t)h - bottom;
		glScissor(left, gl_y, right - left, bottom - top);
		glClear(GL_COLOR_BUFFER_BIT);
	}
	glDisable(GL_SCISSOR_TEST);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	static bool wish_logged = false;
	if (!wish_logged) {
		wish_logged = true;
		U_LOG_W("GL zone wish mask (auto): %ux%u, %u zone rect(s), binary", w, h, rect_count);
	}
	return c->implicit_mask_tex;
}

// XR_DXR_display_zones (#800/#803) — (re)rasterize the zones COMPOSITE mask
// with PER-ZONE opt-in feather (XrDisplayZoneFeatherDXR) into its own R8
// texture. Clear M=0, then each zone draws hard (one scissored clear at 1.0,
// feather_px[i] <= 0 — the default) or with its own inward 0->1 ramp over
// feather_px[i] window pixels (the rings idiom: ascending value WITH
// ascending inset, 2px steps, ramp-width cap 64px then wider steps; small
// zones clamp the inset so the center still reaches 1). Per zone so radii
// can differ. Only called when a frame's zones request feather — all-hard
// frames sample the binary wish raster instead, and the published wish stays
// binary regardless (cosmetics never enter the wish). Re-rasters every
// feathered zones frame (VK-style). No zone_publish_seq interaction:
// composite-only, never published. Rects are window px (top-left); flip Y
// for the bottom-left GL framebuffer. Returns the feather texture, or 0 on
// failure (caller falls back to the binary mask — hard edges, never a lost
// frame).
static GLuint
gl_update_zone_feather_mask(struct comp_gl_compositor *c,
                            const struct xrt_rect *rects,
                            const float *feather_px,
                            uint32_t rect_count,
                            uint32_t w,
                            uint32_t h)
{
	if (w == 0 || h == 0 || rect_count == 0) {
		return 0;
	}

	// (Re)allocate — same R8 texture + FBO block as the wish raster.
	if (c->feather_mask_tex == 0 || c->feather_mask_w != w || c->feather_mask_h != h) {
		if (c->feather_mask_tex != 0) {
			glDeleteTextures(1, &c->feather_mask_tex);
			c->feather_mask_tex = 0;
		}
		if (c->feather_mask_fbo == 0) {
			glGenFramebuffers(1, &c->feather_mask_fbo);
		}
		glGenTextures(1, &c->feather_mask_tex);
		glBindTexture(GL_TEXTURE_2D, c->feather_mask_tex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
		glBindTexture(GL_TEXTURE_2D, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, c->feather_mask_fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->feather_mask_tex, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
		c->feather_mask_w = w;
		c->feather_mask_h = h;
	}

	glBindFramebuffer(GL_FRAMEBUFFER, c->feather_mask_fbo);
	glViewport(0, 0, w, h);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f); // M=0 outside every zone
	glClear(GL_COLOR_BUFFER_BIT);

	// Per-zone: a hard zone is one full-rect clear at 1.0 (inset 0); a
	// feathered zone ramps 0->1 over its OWN radius via the rings idiom —
	// ascending value WITH ascending inset, later (deeper, higher-value)
	// clears overwriting the inner part of earlier ones so the edge keeps
	// the low values and the core reaches 1.
	glEnable(GL_SCISSOR_TEST);
	for (uint32_t i = 0; i < rect_count; i++) {
		const float radius = feather_px[i];
		const bool feathered = radius > 0.0f;
		int32_t steps = 1;
		int32_t step_px = 0;
		if (feathered) {
			step_px = 2;
			steps = (int32_t)(radius / (float)step_px + 0.5f);
			if (steps < 1) {
				steps = 1;
			}
			if (steps > 32) { // beyond a 64px ramp, widen the step instead
				step_px = (int32_t)(radius / 32.0f + 0.5f);
				steps = 32;
			}
		}
		for (int32_t s = 1; s <= steps; s++) {
			const float v = (float)s / (float)steps; // 1.0 for the hard single step
			int32_t min_ext = rects[i].extent.w < rects[i].extent.h ? rects[i].extent.w
			                                                        : rects[i].extent.h;
			int32_t max_inset = (min_ext - 1) / 2;
			if (max_inset < 0) {
				max_inset = 0;
			}
			int32_t inset = feathered ? s * step_px : 0;
			if (inset > max_inset) {
				inset = max_inset;
			}
			int32_t left = rects[i].offset.w + inset;
			int32_t top = rects[i].offset.h + inset;
			int32_t right = rects[i].offset.w + rects[i].extent.w - inset;
			int32_t bottom = rects[i].offset.h + rects[i].extent.h - inset;
			if (left < 0) {
				left = 0;
			}
			if (top < 0) {
				top = 0;
			}
			if (right > (int32_t)w) {
				right = (int32_t)w;
			}
			if (bottom > (int32_t)h) {
				bottom = (int32_t)h;
			}
			if (right <= left || bottom <= top) {
				continue;
			}
			glClearColor(v, 0.0f, 0.0f, 0.0f);
			// Flip Y: window top-left → GL bottom-left framebuffer.
			int32_t gl_y = (int32_t)h - bottom;
			glScissor(left, gl_y, right - left, bottom - top);
			glClear(GL_COLOR_BUFFER_BIT);
		}
	}
	glDisable(GL_SCISSOR_TEST);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	static bool feather_logged = false;
	if (!feather_logged) {
		feather_logged = true;
		U_LOG_W("GL zone feather mask: %ux%u, %u zone rect(s) (composite-only, wish stays binary)", w, h,
		        rect_count);
	}
	return c->feather_mask_tex;
}

/*!
 * #1795 / ADR-044 §7 — build (or rebuild) the private linear-blend target the
 * Local2D flattens draw into, at @p w x @p h.
 *
 * The Local2D twin of gl_ensure_compose_target(), and the same three pieces:
 * a GL_SRGB8_ALPHA8 attachment, GL_FRAMEBUFFER_SRGB on for the flatten draws
 * (so the fixed-function blender works in LINEAR and the OETF is applied
 * exactly once, on write, by the hardware — never shader arithmetic), and a
 * verbatim glCopyImageSubData into the GL_RGBA8 scratch afterwards
 * (gl_publish_local2d_linear). The scratches therefore keep holding ENCODED
 * bytes, so neither reader — the post-weave masked composite (and its #885
 * diag dump) nor the display processor's set_background_2d — changes.
 *
 * Returns false when the flatten must write the scratch directly, exactly as
 * before #1795: the legacy colour hatch (the one switch — checked first, as
 * gl_frame_takes_fast_path does), no glCopyImageSubData (GL < 4.3 / Apple
 * 4.1: a draw into the scratch would re-encode), or an attachment that did not
 * come out framebuffer-complete (latched, logged once).
 *
 * Deliberately NOT gated on GL_EXT_texture_sRGB_decode, for the same reason
 * gl_frame_takes_fast_path() is gated the other way: this path only ever
 * samples with decode ON (the GL default), which every stack can do. It is the
 * legacy non-decoding read that needs the extension; without it an `_SRGB`
 * source is decoded regardless, and only this path re-encodes it.
 */
static bool
gl_ensure_local2d_linear_target(struct comp_gl_compositor *c, uint32_t w, uint32_t h)
{
	if (c->legacy_color || c->local2d_linear_broken || w == 0 || h == 0) {
		return false;
	}
	if (glCopyImageSubData == NULL) {
		static bool warned_no_copy = false;
		if (!warned_no_copy) {
			warned_no_copy = true;
			U_LOG_W("Color (#1795) [gl]: glCopyImageSubData did not resolve (GL 4.3 / ARB_copy_image) — "
			        "Local2D flatten blends in encoded space, as before #1795");
		}
		return false;
	}
	if (c->local2d_linear_tex != 0 && c->local2d_linear_w == w && c->local2d_linear_h == h) {
		return true;
	}

	if (c->local2d_linear_tex != 0) {
		glDeleteTextures(1, &c->local2d_linear_tex);
		c->local2d_linear_tex = 0;
	}
	if (c->local2d_linear_fbo == 0) {
		glGenFramebuffers(1, &c->local2d_linear_fbo);
	}
	glGenTextures(1, &c->local2d_linear_tex);
	glBindTexture(GL_TEXTURE_2D, c->local2d_linear_tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_SRGB8_ALPHA8, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(GL_TEXTURE_2D, 0);

	GLuint prev_fbo = 0;
	glGetIntegerv(GL_FRAMEBUFFER_BINDING, (GLint *)&prev_fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, c->local2d_linear_fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->local2d_linear_tex, 0);
	const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	glBindFramebuffer(GL_FRAMEBUFFER, prev_fbo);
	if (status != GL_FRAMEBUFFER_COMPLETE) {
		U_LOG_W("Color (#1795) [gl]: Local2D flatten target %ux%u is not framebuffer-complete (0x%x) — "
		        "blending in encoded space, as before #1795",
		        w, h, (unsigned)status);
		glDeleteTextures(1, &c->local2d_linear_tex);
		c->local2d_linear_tex = 0;
		c->local2d_linear_broken = true;
		return false;
	}

	c->local2d_linear_w = w;
	c->local2d_linear_h = h;
	// One-off per (re)allocation — a lifecycle event, never per frame.
	U_LOG_W("Color (#1795) [gl]: Local2D flatten target %ux%u storage=GL_SRGB8_ALPHA8 -> scratch=GL_RGBA8 "
	        "(linear blend, encoded once on write, published by glCopyImageSubData)",
	        w, h);
	return true;
}

/*!
 * #1795 — bind the FBO a Local2D flatten draws into, and set the write-side
 * conversion to match. @p linear true: the private GL_SRGB8_ALPHA8 target with
 * GL_FRAMEBUFFER_SRGB on (the previous enable is returned in @p prev_srgb for
 * gl_local2d_flatten_end). @p linear false: the scratch itself, as before.
 */
static void
gl_local2d_flatten_begin(struct comp_gl_compositor *c, GLuint scratch_fbo, bool linear, GLboolean *prev_srgb)
{
	*prev_srgb = glIsEnabled(GL_FRAMEBUFFER_SRGB);
	if (!linear) {
		glBindFramebuffer(GL_FRAMEBUFFER, scratch_fbo);
		return;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, c->local2d_linear_fbo);
	// The PASS owns this enable, not a draw (#1610): on for the clear + every
	// layer of this flatten, restored by gl_local2d_flatten_end.
	glEnable(GL_FRAMEBUFFER_SRGB);
}

/*!
 * #1795 — publish the linear-blend flatten into its scratch.
 *
 * `glCopyImageSubData`, deliberately, for the reason gl_publish_compose_to_atlas
 * spells out: GL_SRGB8_ALPHA8 and GL_RGBA8 are the same 32-bit RGBA class, so
 * this moves the ENCODED bytes the sRGB attachment just wrote without touching
 * them. A draw or a glBlitFramebuffer would risk re-applying the transfer
 * function. Do not "optimise" it into a draw.
 */
static void
gl_publish_local2d_linear(struct comp_gl_compositor *c, GLuint scratch_tex, uint32_t w, uint32_t h)
{
	glCopyImageSubData(c->local2d_linear_tex, GL_TEXTURE_2D, 0, 0, 0, 0, //
	                   scratch_tex, GL_TEXTURE_2D, 0, 0, 0, 0,           //
	                   (GLsizei)w, (GLsizei)h, 1);
}

//! #1795 — the other half of gl_local2d_flatten_begin: restore the write-side
//! conversion, then publish the linear-blend flatten into @p scratch_tex.
static void
gl_local2d_flatten_end(
    struct comp_gl_compositor *c, bool linear, GLboolean prev_srgb, GLuint scratch_tex, uint32_t w, uint32_t h)
{
	if (!linear) {
		return;
	}
	if (!prev_srgb) {
		glDisable(GL_FRAMEBUFFER_SRGB);
	}
	gl_publish_local2d_linear(c, scratch_tex, w, h);
}

// #439 Phase 3 — draw one Local2D layer into the currently-bound flatten FBO
// (premultiplied or straight "over"). Assumes program_window_space is bound and
// the loc_* uniforms fetched by the caller. Dest rect clips to the window region;
// Y is flipped for the bottom-left GL framebuffer. @p linear: the bound FBO is
// the #1795 GL_SRGB8_ALPHA8 flatten target with GL_FRAMEBUFFER_SRGB on.
static void
gl_flatten_one_local2d_layer(struct comp_gl_compositor *c,
                             struct comp_layer *layer,
                             uint32_t region_w,
                             uint32_t region_h,
                             GLint loc_rect,
                             GLint loc_tex,
                             GLint loc_src,
                             bool linear)
{
	struct xrt_swapchain *sc = layer->sc_array[0];
	if (sc == NULL) {
		return;
	}
	struct comp_gl_swapchain *gsc = gl_swapchain(sc);
	uint32_t img_idx = layer->data.local_2d.sub.image_index;
	if (img_idx >= gsc->image_count) {
		return;
	}
	GLuint src_tex = gsc->textures[img_idx];

	const struct xrt_rect *dr = &layer->data.local_2d.rect;
	float dx = (float)dr->offset.w;
	float dy = (float)dr->offset.h;
	float dw = (float)dr->extent.w;
	float dh = (float)dr->extent.h;
	if (dw <= 0.0f || dh <= 0.0f) {
		return;
	}

	// NDC rect for the positioned-quad VS. Window pixels are top-left origin;
	// flip Y for the bottom-left GL framebuffer: the panel's GL bottom edge is
	// region_h - (dy + dh).
	float nx = dx / (float)region_w * 2.0f - 1.0f;
	float ny = ((float)region_h - (dy + dh)) / (float)region_h * 2.0f - 1.0f;
	float nw = dw / (float)region_w * 2.0f;
	float nh = dh / (float)region_h * 2.0f;

	// App sub-rect within the swapchain image (normalized). Default full.
	struct xrt_normalized_rect nr = layer->data.local_2d.sub.norm_rect;
	if (nr.w <= 0.0f || nr.h <= 0.0f) {
		nr.x = 0.0f;
		nr.y = 0.0f;
		nr.w = 1.0f;
		nr.h = 1.0f;
	}
	// VS_WINDOW_SPACE maps the NDC top to v_uv.y=0; combined with the GL
	// bottom-left flip above, sample the source bottom-up so the panel is
	// upright. flip_y inverts that.
	float src_x = nr.x;
	float src_w = nr.w;
	float src_y, src_h;
	if (layer->data.flip_y) {
		src_y = nr.y;
		src_h = nr.h;
	} else {
		src_y = nr.y + nr.h;
		src_h = -nr.h;
	}

	bool unpremult = (layer->data.flags & XRT_LAYER_COMPOSITION_UNPREMULTIPLIED_ALPHA_BIT) != 0;
	glEnable(GL_BLEND);
	if (unpremult) {
		glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	} else {
		glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	}

	glActiveTexture(GL_TEXTURE0);
	// #1795: the read follows the flatten's TARGET, never this frame's
	// compose_active (the flatten is not part of the atlas pass). Into the
	// GL_SRGB8_ALPHA8 flatten target (the honest path) sample the layer as
	// its declared format — an `_SRGB` source decodes, a GL_RGBA8 source is
	// read as the linear values it holds — so the blend is linear and the
	// target encodes once. Into the GL_RGBA8 scratch (legacy hatch / no
	// copy) keep the non-decoding read: the app's bytes pass through as
	// before. Either way the scratch ends up ENCODED, the space the POST-weave
	// composite mixes with the DP's output.
	gl_bind_layer_source(GL_TEXTURE_2D, src_tex, /*compose=*/linear);
	glUniform1i(loc_tex, 0);
	glUniform4f(loc_rect, nx, ny, nw, nh);
	glUniform4f(loc_src, src_x, src_y, src_w, src_h);
	glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

// #439 Phase 3 — flatten this frame's OVER Local2D layers into local2d_scratch
// (the `twod` source). Clears transparent, draws each layer in list order (later
// = on top). #491 part 3: under-layers (before the projection in list order,
// proj_idx) are the DP backdrop and are skipped here.
static void
gl_flatten_local_2d_layers(struct comp_gl_compositor *c, uint32_t region_w, uint32_t region_h, int32_t proj_idx)
{
	// #1795: blend in linear through the private sRGB target, publish encoded.
	const bool linear = gl_ensure_local2d_linear_target(c, region_w, region_h);
	GLboolean prev_srgb = GL_FALSE;
	gl_local2d_flatten_begin(c, c->local2d_scratch_fbo, linear, &prev_srgb);
	glViewport(0, 0, region_w, region_h);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f); // transparent → desktop where uncovered (final.a=0)
	glClear(GL_COLOR_BUFFER_BIT);

	glUseProgram(c->program_window_space);
	glBindVertexArray(c->vao_empty);
	GLint loc_rect = glGetUniformLocation(c->program_window_space, "u_rect");
	GLint loc_tex = glGetUniformLocation(c->program_window_space, "u_texture");
	GLint loc_src = glGetUniformLocation(c->program_window_space, "u_src_rect");

	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		struct comp_layer *layer = &c->layer_accum.layers[i];
		if (layer->data.type != XRT_LAYER_LOCAL_2D) {
			continue;
		}
		// #491 part 3 — under-layers are the DP backdrop (handled pre-weave).
		if (proj_idx >= 0 && (int32_t)i < proj_idx) {
			continue;
		}
		gl_flatten_one_local2d_layer(c, layer, region_w, region_h, loc_rect, loc_tex, loc_src, linear);
	}

	glDisable(GL_BLEND);
	glBindTexture(GL_TEXTURE_2D, 0);
	gl_local2d_flatten_end(c, linear, prev_srgb, c->local2d_scratch_tex, region_w, region_h);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

// #491 part 3 — flatten this frame's 2D-UNDER Local2D layers (before the
// projection in list order) into backdrop_scratch PRE-weave and return its GL
// texture name (+ region dims) so the caller hands it to the DP via
// set_background_2d (the DP composites `backdrop over captured-desktop` under the
// 3D). Returns 0 (out dims 0) when there are no under-layers.
//
// NOTE: the GL Leia DP is chroma-key-only (no WGC compose-under-bg path, see
// project_leia_transparency_model) → the backdrop has nowhere to composite, so
// the GL leg's set_background_2d is a VISUAL NO-OP today; the wiring lands so it
// works once GL transparency/compose lands (separate deferred follow-up).
static GLuint
gl_flatten_backdrop_2d(struct comp_gl_compositor *c, uint32_t dst_w, uint32_t dst_h, uint32_t *out_w,
                       uint32_t *out_h)
{
	*out_w = 0;
	*out_h = 0;
	if (!c->local_2d_last_frame) {
		return 0;
	}

	// Under = Local2D layers BEFORE the projection. No projection ⟹ no backdrop.
	int32_t proj_idx = -1;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		enum xrt_layer_type t = c->layer_accum.layers[i].data.type;
		if (t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH) {
			proj_idx = (int32_t)i;
			break;
		}
	}
	if (proj_idx < 0) {
		return 0;
	}
	bool have_under = false;
	for (int32_t i = 0; i < proj_idx; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_LOCAL_2D) {
			have_under = true;
			break;
		}
	}
	if (!have_under) {
		return 0;
	}

	uint32_t region_w = dst_w;
	uint32_t region_h = dst_h;
	if (region_w == 0 || region_h == 0) {
		return 0;
	}
	if (!gl_ensure_color_tex_fbo(&c->backdrop_scratch_tex, &c->backdrop_scratch_fbo, &c->backdrop_scratch_w,
	                             &c->backdrop_scratch_h, region_w, region_h)) {
		return 0;
	}

	// #1795: same contract as the over-flatten — linear blend, encoded bytes.
	const bool linear = gl_ensure_local2d_linear_target(c, region_w, region_h);
	GLboolean prev_srgb = GL_FALSE;
	gl_local2d_flatten_begin(c, c->backdrop_scratch_fbo, linear, &prev_srgb);
	glViewport(0, 0, region_w, region_h);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f); // transparent where no under-layer covers
	glClear(GL_COLOR_BUFFER_BIT);

	glUseProgram(c->program_window_space);
	glBindVertexArray(c->vao_empty);
	GLint loc_rect = glGetUniformLocation(c->program_window_space, "u_rect");
	GLint loc_tex = glGetUniformLocation(c->program_window_space, "u_texture");
	GLint loc_src = glGetUniformLocation(c->program_window_space, "u_src_rect");

	for (int32_t i = 0; i < proj_idx; i++) {
		struct comp_layer *layer = &c->layer_accum.layers[i];
		if (layer->data.type != XRT_LAYER_LOCAL_2D) {
			continue;
		}
		gl_flatten_one_local2d_layer(c, layer, region_w, region_h, loc_rect, loc_tex, loc_src, linear);
	}

	glDisable(GL_BLEND);
	glBindTexture(GL_TEXTURE_2D, 0);
	gl_local2d_flatten_end(c, linear, prev_srgb, c->backdrop_scratch_tex, region_w, region_h);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	static bool logged = false;
	if (!logged) {
		logged = true;
		U_LOG_W("GL #491 part3: flattened 2D-under backdrop %ux%u (handed to DP set_background_2d; "
		        "GL DP is chroma-key-only → visual no-op until GL compose lands)",
		        region_w, region_h);
	}

	*out_w = region_w;
	*out_h = region_h;
	return c->backdrop_scratch_tex;
}

// Weave the (cropped) atlas into an arbitrary target FBO — same crop logic as
// gl_crop_and_process_dp, but lets the caller redirect the DP output into a
// texture FBO (the post-weave composite needs the weave in a sampleable tex).
static void
gl_dp_weave_to_fbo(struct comp_gl_compositor *c, GLuint atlas_tex, GLuint target_fbo, uint32_t output_w,
                   uint32_t output_h)
{
	// #542: same effective-layout source as gl_crop_and_process_dp.
	uint32_t eff_cols = c->eff_cols > 0 ? c->eff_cols : c->tile_columns;
	uint32_t eff_rows = c->eff_rows > 0 ? c->eff_rows : c->tile_rows;
	uint32_t eff_tile_w = c->eff_tile_w > 0 ? c->eff_tile_w : c->view_width;
	uint32_t eff_tile_h = c->eff_tile_h > 0 ? c->eff_tile_h : c->view_height;
	uint32_t content_w = eff_cols * eff_tile_w;
	uint32_t content_h = eff_rows * eff_tile_h;
	GLuint dp_tex = atlas_tex;

	if (content_w != c->atlas_tex_width || content_h != c->atlas_tex_height) {
		if (c->dp_input_width != content_w || c->dp_input_height != content_h) {
			if (c->dp_input_texture != 0) {
				glDeleteTextures(1, &c->dp_input_texture);
			}
			glGenTextures(1, &c->dp_input_texture);
			glBindTexture(GL_TEXTURE_2D, c->dp_input_texture);
			glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, content_w, content_h, 0, GL_RGBA, GL_UNSIGNED_BYTE,
			             NULL);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
			glBindTexture(GL_TEXTURE_2D, 0);
			c->dp_input_width = content_w;
			c->dp_input_height = content_h;
		}
		glBindFramebuffer(GL_READ_FRAMEBUFFER, c->fbo);
		glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, atlas_tex, 0);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, c->dp_crop_fbo);
		glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, c->dp_input_texture,
		                       0);
		glBlitFramebuffer(0, 0, content_w, content_h, 0, 0, content_w, content_h, GL_COLOR_BUFFER_BIT,
		                  GL_NEAREST);

		/*
		 * #885 diag (DXR_WEAVE_REPAINT_DIAG=1): the plug-in-side probes show
		 * the DP receives an EMPTY dp_input on the repaint thread from its 3rd
		 * call onward, while the app thread's stays correct. Probe THIS blit:
		 * per-thread few-shot — READ-fbo status, blit GL error, a texel of the
		 * SOURCE atlas and of the DEST dp_input at the same spot the plug-in
		 * reads black. Names whether the source is already empty on this
		 * thread or the blit drops the pixels.
		 */
		{
			static int diag = -1;
			if (diag < 0) {
				const char *e = getenv("DXR_WEAVE_REPAINT_DIAG");
				diag = (e != NULL && e[0] == '1') ? 1 : 0;
			}
			if (diag == 1) {
#ifdef XRT_OS_WINDOWS
				static DWORD s_tid[2] = {0, 0};
				static ULONGLONG s_last_ms[2] = {0, 0};
				DWORD tid = GetCurrentThreadId();
				int slot = -1;
				for (int i = 0; i < 2; i++) {
					if (s_tid[i] == tid) { slot = i; break; }
					if (s_tid[i] == 0) { s_tid[i] = tid; slot = i; break; }
				}
				ULONGLONG now_ms = GetTickCount64();
				if (slot >= 0 && now_ms - s_last_ms[slot] >= 2000) {
					s_last_ms[slot] = now_ms;
					GLenum blit_err = glGetError();
					// w/4 keeps the texel inside zone A content across modes — the
				// tile CENTRE sits on zone A right edge in 4-view tiles.
				GLint tx = (GLint)(eff_tile_w / 4), ty = (GLint)(eff_tile_h / 2);
					uint8_t src_px[4] = {0}, dst_px[4] = {0};
					// READ fbo still has the atlas attached.
					GLenum rd_status = glCheckFramebufferStatus(GL_READ_FRAMEBUFFER);
					glReadPixels(tx, ty, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, src_px);
					glBindFramebuffer(GL_READ_FRAMEBUFFER, c->dp_crop_fbo);
					glReadPixels(tx, ty, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, dst_px);
					glBindFramebuffer(GL_READ_FRAMEBUFFER, c->fbo);
					U_LOG_W("#885 crop diag tid=%lu atlas_tex=%u dp_input=%u rd_status=0x%x "
					        "blit_err=0x%x src(%d,%d)=(%u,%u,%u,%u) dst=(%u,%u,%u,%u)",
					        (unsigned long)tid, atlas_tex, c->dp_input_texture,
					        (unsigned)rd_status, (unsigned)blit_err, tx, ty, src_px[0],
					        src_px[1], src_px[2], src_px[3], dst_px[0], dst_px[1], dst_px[2],
					        dst_px[3]);
				}
#endif
			}
		}

		glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
		dp_tex = c->dp_input_texture;
	}

	// Canvas params are always 0 — the DP weaves the full client window.
	glBindFramebuffer(GL_FRAMEBUFFER, target_fbo);
	glViewport(0, 0, output_w, output_h);
	xrt_display_processor_gl_process_atlas(c->display_processor, dp_tex, eff_tile_w, eff_tile_h,
	                                       eff_cols, eff_rows, GL_RGBA8, output_w, output_h,
	                                       0, 0, 0, 0);
}

// #439 Phase 3 — the post-weave masked composite. Runs INSTEAD of the plain
// gl_crop_and_process_dp present when an explicit submitted mask or Local2D
// layers are present. Flattens the 2D, resolves the mask (explicit tex or
// implicit raster), redirects the DP weave into weave_tex, then lerps
// M*weave + (1-M)*twod into target_fbo (the window). Returns false → caller
// falls through to the plain present.
static bool
gl_composite_local_2d(struct comp_gl_compositor *c, GLuint atlas_tex, GLuint target_fbo, uint32_t output_w,
                      uint32_t output_h, bool reuse_twod)
{
	// XR_DXR_display_zones: a zones frame ALWAYS runs the composite (the
	// MODE_ZONES pass gates the weave by the binary zone raster — pixels
	// outside every zone go to the 2D flatten / transparent even with zero
	// Local2D layers); the sticky mask + implicit-mask rules are inert.
	struct comp_gl_zone_mask *mask = c->active_zone_mask;
	const bool zones_frame = c->zones_frame;
	const bool have_explicit = !zones_frame && (mask != NULL && mask->submitted && mask->tex != 0);
	const bool have_local_2d = c->local_2d_last_frame;
	if ((!zones_frame && !have_explicit && !have_local_2d) || c->program_masked_composite == 0 ||
	    output_w == 0 || output_h == 0) {
		return false;
	}

	// #491 part 3 — split Local2D by list order vs the projection: layers BEFORE
	// the projection are the 2D-under backdrop (handed to the DP pre-weave) and
	// are excluded from the overlay mask + flatten here.
	int32_t proj_idx = -1;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		enum xrt_layer_type t = c->layer_accum.layers[i].data.type;
		if (t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH) {
			proj_idx = (int32_t)i;
			break;
		}
	}

	// weave_tex + local2d_scratch are both window-sized; (re)allocate them
	// together under one dims guard (composite_scratch_w/h is the canonical
	// pair). The inner ensure's throwaway dims are fine — it only runs when the
	// guard already decided a (re)alloc is needed.
	if (c->weave_tex == 0 || c->local2d_scratch_tex == 0 || c->composite_scratch_w != output_w ||
	    c->composite_scratch_h != output_h) {
		uint32_t tmp_w = 0, tmp_h = 0;
		gl_ensure_color_tex_fbo(&c->weave_tex, &c->weave_fbo, &tmp_w, &tmp_h, output_w, output_h);
		tmp_w = 0;
		tmp_h = 0;
		gl_ensure_color_tex_fbo(&c->local2d_scratch_tex, &c->local2d_scratch_fbo, &tmp_w, &tmp_h, output_w,
		                        output_h);
		c->composite_scratch_w = output_w;
		c->composite_scratch_h = output_h;
	}

	// Resolve the mask texture. Zones frame (XR_DXR_display_zones, #801):
	// ALWAYS the BINARY zone raster — per ADR-027 the wish is HARDWARE-only
	// and composition follows zone geometry + alpha, so an explicit frame
	// wish never gates blending; it routes to the DP publish only (the
	// live same-context authoring texture, referenced-at-frame-end =
	// consume current authored state, no submit required — mirroring
	// zone_mask_submit's no-staging contract). #803: when any zone
	// requests feather, the composite samples a separately-rastered
	// per-zone feather mask instead; the published wish stays binary
	// regardless (cosmetics never enter the wish). Legacy: explicit
	// submitted mask wins; else implicit.
	GLuint mask_tex = 0;
	if (zones_frame) {
		struct xrt_rect zone_rects[XRT_MAX_LAYERS];
		float zone_feathers[XRT_MAX_LAYERS];
		bool any_feather = false;
		uint32_t zone_rect_count = 0;
		for (uint32_t i = 0; i < c->layer_accum.layer_count && zone_rect_count < XRT_MAX_LAYERS; i++) {
			if (c->layer_accum.layers[i].data.type != XRT_LAYER_ZONE_3D) {
				continue;
			}
			zone_feathers[zone_rect_count] = c->layer_accum.layers[i].data.zone_3d.feather_px;
			if (zone_feathers[zone_rect_count] > 0.0f) {
				any_feather = true;
			}
			zone_rects[zone_rect_count++] = c->layer_accum.layers[i].data.zone_3d.rect;
		}
		mask_tex = gl_update_zone_wish_mask(c, zone_rects, zone_rect_count, output_w, output_h);

		if (c->frame_wish != NULL && c->frame_wish->tex != 0) {
			// P4 publish source + seq: the explicit wish (the live
			// authoring texture — same-context, matching the GL
			// no-staging contract) — PUBLISH-ONLY (#801), never the
			// composite mask. Bump the generation on a source change
			// (pointer flip; GL masks carry no author generation, so a
			// same-pointer re-author keeps its seq).
			c->zone_publish_tex = c->frame_wish->tex;
			c->zone_publish_w = c->frame_wish->w;
			c->zone_publish_h = c->frame_wish->h;
			if (c->zone_frame_wish_last != c->frame_wish) {
				c->zone_frame_wish_last = c->frame_wish;
				c->zone_publish_seq++;
			}
		} else if (mask_tex != 0) {
			// P4 publish source + seq: the auto raster — bump the
			// generation only when the rect set / dims actually
			// changed (or the source flipped explicit -> auto).
			bool wish_dirty = c->zone_frame_wish_last != NULL ||
			                  c->zone_wish_rect_count != zone_rect_count ||
			                  c->zone_publish_w != output_w || c->zone_publish_h != output_h;
			for (uint32_t i = 0; !wish_dirty && i < zone_rect_count; i++) {
				if (memcmp(&c->zone_wish_rects[i], &zone_rects[i], sizeof(zone_rects[i])) != 0) {
					wish_dirty = true;
				}
			}
			if (wish_dirty) {
				c->zone_frame_wish_last = NULL;
				memcpy(c->zone_wish_rects, zone_rects, sizeof(zone_rects[0]) * zone_rect_count);
				c->zone_wish_rect_count = zone_rect_count;
				c->zone_publish_seq++;
			}
			c->zone_publish_tex = mask_tex;
			c->zone_publish_w = output_w;
			c->zone_publish_h = output_h;
		}

		// #803 — feather is a composite-only cosmetic; raster failure
		// falls back to the binary mask (hard edges, never a lost frame).
		if (any_feather) {
			GLuint ftex = gl_update_zone_feather_mask(c, zone_rects, zone_feathers, zone_rect_count,
			                                          output_w, output_h);
			if (ftex != 0) {
				mask_tex = ftex;
			}
		}
	} else if (have_explicit) {
		mask_tex = mask->tex;
	} else {
		struct xrt_rect rects[XRT_MAX_LAYERS];
		uint32_t rect_count = 0;
		for (uint32_t i = 0; i < c->layer_accum.layer_count && rect_count < XRT_MAX_LAYERS; i++) {
			if (c->layer_accum.layers[i].data.type != XRT_LAYER_LOCAL_2D) {
				continue;
			}
			if (proj_idx >= 0 && (int32_t)i < proj_idx) {
				continue; // under-layer (backdrop) — not part of the overlay mask
			}
			rects[rect_count++] = c->layer_accum.layers[i].data.local_2d.rect;
		}
		mask_tex = gl_update_implicit_mask(c, rects, rect_count, output_w, output_h);
	}
	if (mask_tex == 0) {
		return false;
	}

	/*
	 * #885 diag (DXR_WEAVE_REPAINT_DIAG=1): name the composite's INPUTS on a
	 * repaint vs an app frame. The composite reads layer_accum + per-frame
	 * flags live, and a repaint replays between (or racing) app submissions —
	 * if any input below differs from the adjacent app frame, that input is
	 * the bug. Logs a few of each kind, then goes quiet.
	 */
	{
		static int diag = -1;
		if (diag < 0) {
			const char *e = getenv("DXR_WEAVE_REPAINT_DIAG");
			diag = (e != NULL && e[0] == '1') ? 1 : 0;
		}
		if (diag == 1) {
			static int logged_app = 0, logged_rp = 0;
			int *counter = reuse_twod ? &logged_rp : &logged_app;
			if (*counter < 6) {
				(*counter)++;
				char rects_str[256] = {0};
				size_t off = 0;
				uint32_t zc = 0;
				for (uint32_t i = 0; i < c->layer_accum.layer_count && off < sizeof(rects_str) - 40;
				     i++) {
					const struct xrt_layer_data *ld = &c->layer_accum.layers[i].data;
					if (ld->type == XRT_LAYER_ZONE_3D) {
						zc++;
						off += (size_t)snprintf(rects_str + off, sizeof(rects_str) - off,
						                        " z[%d,%d %dx%d]", ld->zone_3d.rect.offset.w,
						                        ld->zone_3d.rect.offset.h, ld->zone_3d.rect.extent.w,
						                        ld->zone_3d.rect.extent.h);
					} else if (ld->type == XRT_LAYER_LOCAL_2D) {
						off += (size_t)snprintf(rects_str + off, sizeof(rects_str) - off,
						                        " l[%d,%d %dx%d]", ld->local_2d.rect.offset.w,
						                        ld->local_2d.rect.offset.h, ld->local_2d.rect.extent.w,
						                        ld->local_2d.rect.extent.h);
					}
				}
				U_LOG_W("#885 diag %s: layers=%u zone3d=%u zones_frame=%d explicit=%d local2d=%d "
				        "mask_tex=%u in_frame=%d%s",
				        reuse_twod ? "REPAINT" : "app", c->layer_accum.layer_count, zc,
				        (int)zones_frame, (int)have_explicit, (int)have_local_2d, mask_tex,
				        (int)c->repaint.app_frame_in_progress, rects_str);
			}
		}
	}

	// Flatten the Local2D layers (the twod source). With no Local2D layers (a
	// pure explicit-mask frame) the scratch stays transparent → the masked
	// region shows the desktop, matching the VK leg.
	// Zones frame: flatten ALL Local2D layers (no under/over split — 2D-under
	// is reserved in v1); with zero Local2D layers the clear-only scratch
	// means MODE_ZONES writes M·weave over transparent — pixels outside
	// every zone present alpha 0.
	/*
	 * #875 DEPOSIT half — the only part of this composite that reads app-owned
	 * memory. Both flattens below sample the app's own Local2D swapchain
	 * textures, so they run on the APP FRAME ONLY and land in
	 * compositor-owned scratch (local2d_scratch_tex / the backdrop texture).
	 *
	 * A repaint (reuse_twod) skips them and lerps from what the last app frame
	 * deposited. Re-running them would sample textures the app has since
	 * reacquired and redrawn — the 2D-bubble flicker found on D3D11 and D3D12.
	 */
	/*
	 * #868 probe: DXR_WEAVE_REPAINT_REFLATTEN=1 makes a repaint re-run the
	 * deposit half. That VIOLATES the app-owned-state rule and must never be a
	 * default — it exists to answer one question in one run: is the black 2D
	 * zone caused by reusing the deposited flatten, or by something else in the
	 * replay? If the zone comes back with this set, the scratch is not
	 * surviving between the app frame and the repaint.
	 */
	{
		static int reflatten = -1;
		if (reflatten < 0) {
			const char *e = getenv("DXR_WEAVE_REPAINT_REFLATTEN");
			reflatten = (e != NULL && e[0] == '1') ? 1 : 0;
		}
		if (reflatten == 1) {
			reuse_twod = false;
		}
	}

	if (!reuse_twod) {
		if (have_local_2d) {
			gl_flatten_local_2d_layers(c, output_w, output_h, zones_frame ? -1 : proj_idx);
		} else {
			glBindFramebuffer(GL_FRAMEBUFFER, c->local2d_scratch_fbo);
			glViewport(0, 0, output_w, output_h);
			glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
			glClear(GL_COLOR_BUFFER_BIT);
			glBindFramebuffer(GL_FRAMEBUFFER, 0);
		}

		// #491 part 3 — flatten the 2D-under layers PRE-weave and hand them to the DP
		// (it composites `backdrop over captured-desktop` under the 3D weave). 0 ⟹ no
		// under-layers. Must precede the weave redirect below.
		uint32_t bd_w = 0, bd_h = 0;
		GLuint bd_tex = gl_flatten_backdrop_2d(c, output_w, output_h, &bd_w, &bd_h);
		c->repaint.backdrop_tex = bd_tex;
		c->repaint.backdrop_w = bd_w;
		c->repaint.backdrop_h = bd_h;
	}

	// The DP always needs the backdrop re-handed to it: it is per-frame state
	// on the display processor, not a texture the DP retains across weaves.
	xrt_display_processor_gl_set_background_2d(c->display_processor, c->repaint.backdrop_tex,
	                                          c->repaint.backdrop_w, c->repaint.backdrop_h);

	// Redirect the DP weave into weave_tex.
	gl_dp_weave_to_fbo(c, atlas_tex, c->weave_fbo, output_w, output_h);

	/*
	 * #885 diag part 2 (same DXR_WEAVE_REPAINT_DIAG=1 gate): dump the three
	 * composite inputs of the FIRST repaint — and the first app frame, for the
	 * control pair — to %TEMP%\dxr_gl_diag_*.png. Mask is R8; the red channel
	 * is M (red = keep weave, black = show 2D).
	 */
	{
		static int diag2 = -1;
		if (diag2 < 0) {
			const char *e = getenv("DXR_WEAVE_REPAINT_DIAG");
			diag2 = (e != NULL && e[0] == '1') ? 1 : 0;
		}
		static bool dumped_rp = false, dumped_app = false;
		bool *dumped = reuse_twod ? &dumped_rp : &dumped_app;
		// Dump the app frame only AFTER the first repaint dump, so the pair is
		// adjacent in time (a frame-0 app dump catches pre-content scratch).
		if (diag2 == 1 && !*dumped && (reuse_twod || dumped_rp)) {
			*dumped = true;
			const char *tag = reuse_twod ? "repaint" : "app";
			const char *tmp = getenv("TEMP");
			GLuint dump_fbo = 0;
			glGenFramebuffers(1, &dump_fbo);
			GLuint texs[4] = {c->weave_tex, c->local2d_scratch_tex, mask_tex, atlas_tex};
			const char *names[4] = {"weave", "twod", "mask", "atlas"};
			for (int t = 0; tmp != NULL && t < 4; t++) {
				const uint32_t tw = (t == 3) ? c->atlas_tex_width : output_w;
				const uint32_t th = (t == 3) ? c->atlas_tex_height : output_h;
				if (tw == 0 || th == 0) {
					continue;
				}
				glBindFramebuffer(GL_FRAMEBUFFER, dump_fbo);
				glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
				                       texs[t], 0);
				if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
					continue;
				}
				uint8_t *px = (uint8_t *)malloc((size_t)tw * th * 4);
				if (px == NULL) {
					continue;
				}
				glReadPixels(0, 0, (GLsizei)tw, (GLsizei)th, GL_RGBA, GL_UNSIGNED_BYTE, px);
				// Force A=255 and flip to top-down for the PNG.
				for (size_t i = 3; i < (size_t)tw * th * 4; i += 4) {
					px[i] = 255;
				}
				char path[512];
				snprintf(path, sizeof(path), "%s/dxr_gl_diag_%s_%s.png", tmp, tag, names[t]);
				uint8_t *flipped = (uint8_t *)malloc((size_t)tw * th * 4);
				if (flipped != NULL) {
					for (uint32_t y = 0; y < th; y++) {
						memcpy(flipped + (size_t)y * tw * 4,
						       px + (size_t)(th - 1 - y) * tw * 4, (size_t)tw * 4);
					}
					stbi_write_png(path, (int)tw, (int)th, 4, flipped, (int)(tw * 4));
					free(flipped);
				}
				free(px);
			}
			glBindFramebuffer(GL_FRAMEBUFFER, 0);
			if (dump_fbo != 0) {
				glDeleteFramebuffers(1, &dump_fbo);
			}
			U_LOG_W("#885 diag: dumped %s composite inputs to %%TEMP%%\\dxr_gl_diag_%s_*.png", tag, tag);
		}
	}

	// Lerp M*weave + (1-M)*twod into the window framebuffer.
	glBindFramebuffer(GL_FRAMEBUFFER, target_fbo);
	glViewport(0, 0, output_w, output_h);
	glDisable(GL_BLEND);
	glDisable(GL_SCISSOR_TEST);
	glUseProgram(c->program_masked_composite);
	glBindVertexArray(c->vao_empty);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, c->local2d_scratch_tex);
	glActiveTexture(GL_TEXTURE1);
	glBindTexture(GL_TEXTURE_2D, mask_tex);
	glActiveTexture(GL_TEXTURE2);
	glBindTexture(GL_TEXTURE_2D, c->weave_tex);
	glUniform1i(glGetUniformLocation(c->program_masked_composite, "u_twod"), 0);
	glUniform1i(glGetUniformLocation(c->program_masked_composite, "u_mask"), 1);
	glUniform1i(glGetUniformLocation(c->program_masked_composite, "u_weave"), 2);
	// #491: the implicit (auto) Local2D mask composites the 2D over the weave by
	// its own premultiplied alpha (translucent 2D reveals the 3D scene). The
	// explicit authored mask keeps the hard M-lerp.
	// XR_DXR_display_zones: MODE_ZONES (twod + (1−a)·(M·weave)) — the binary
	// zone raster (or the #803 feather ramp) gates only the WEAVE; Local2D
	// content composites on top by its own alpha (ADR-027/#801: the wish is
	// hardware-only; composition follows zone geometry + alpha). Formerly
	// the hard M-lerp, which multiplied overlays away inside zones and
	// dimmed the feathered edge.
	int composite_mode; // 0 = hard M-lerp, 1 = #491 premul over, 2 = zones
	if (zones_frame) {
		composite_mode = 2;
	} else if (have_explicit) {
		composite_mode = 0;
	} else {
		composite_mode = 1;
	}
	glUniform1i(glGetUniformLocation(c->program_masked_composite, "u_composite_mode"), composite_mode);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glActiveTexture(GL_TEXTURE0);

	static bool composite_logged = false;
	if (!composite_logged) {
		U_LOG_W("GL Local2D composite: %ux%u region, %s mask, twod=%s (mode=%d)", output_w, output_h,
		        zones_frame ? "zone" : (have_explicit ? "explicit" : "implicit"),
		        have_local_2d ? "local2d layers" : "(empty)", composite_mode);
		composite_logged = true;
	}
	return true;
}

// #224 / ADR-027 hardware-DP zone leg (P4) — one-time DP zone-capability
// probe, cached on the compositor. Returns true when the DP consumes
// published zone masks; caps are then in c->zone_dp_caps. Requires the
// compositor's GL context current (like every DP call on this leg).
static bool
gl_zone_dp_supported(struct comp_gl_compositor *c)
{
	if (c->display_processor == NULL) {
		return false;
	}
	if (c->zone_dp_state == 0) { // 0 = unqueried, 1 = supported, 2 = legacy
		struct xrt_dp_local_zone_caps caps = {};
		caps.struct_size = sizeof(caps);
		bool ok = xrt_display_processor_gl_get_local_zone_caps(c->display_processor, &caps);
		c->zone_dp_state = (ok && caps.supported != 0) ? 1 : 2;
		if (c->zone_dp_state == 1) {
			c->zone_dp_caps = caps;
			U_LOG_W("GL zone DP: local zones supported, grid %ux%u max_mask %ux%u max_hz %u "
			        "wish_fractional=%u granularity=%u",
			        caps.zone_grid_width, caps.zone_grid_height, caps.max_mask_width,
			        caps.max_mask_height, caps.max_update_hz, caps.wish_fractional,
			        caps.switch_granularity);
		}
	}
	return c->zone_dp_state == 1;
}

// Keep the DP's view of this client's zone mask in sync with the
// compositor's — the GL clone of d3d11_sync_zone_mask_to_dp. Called once per
// layer_commit while the compositor's GL context is still current (after the
// present-path composite, before the context restore), so the DP can sample
// the texture during the call with plain GL command ordering. Zones frame:
// the WISH this frame's composite resolved (the explicit authoring texture
// or the auto raster) — 0 on paths that never ran the composite; legacy
// frame: the sticky submitted mask. No resolvable source drives the
// clear-on-deactivate edge, once.
static void
gl_sync_zone_mask_to_dp(struct comp_gl_compositor *c)
{
	if (!gl_zone_dp_supported(c)) {
		return; // legacy DP — tier-1 global fallback path unchanged.
	}

	GLuint tex = 0;
	uint32_t mask_w = 0;
	uint32_t mask_h = 0;
	if (c->zones_frame) {
		tex = c->zone_publish_tex;
		mask_w = c->zone_publish_w;
		mask_h = c->zone_publish_h;
	} else {
		struct comp_gl_zone_mask *mask = c->active_zone_mask;
		if (mask != NULL && mask->submitted && mask->tex != 0) {
			tex = mask->tex;
			mask_w = mask->w;
			mask_h = mask->h;
		}
	}

	if (tex == 0) {
		if (c->zone_published) {
			xrt_display_processor_gl_clear_local_zone_mask(c->display_processor);
			c->zone_published = false;
#ifdef XRT_OS_WINDOWS
			// #2671: a clear hands the lens back to the mode authority; while
			// the window is hidden (or, #3118, off the primary screen) that
			// stays 2D.
			if (c->window_hidden || c->seg_primary_uncovered) {
				xrt_display_processor_gl_request_display_mode(c->display_processor, false);
			}
#endif
		}
		return;
	}

#ifdef XRT_OS_WINDOWS
	/*
	 * #2671: no zone wish while the window is hidden. A zone-capable DP turns
	 * its verdict into a lens request on each content change, which would undo
	 * the visibility gate's 2D. Withheld, not cleared (a clear hands the lens to
	 * the mode authority, which may be 3D); the first publish after the window
	 * is seen again starts from scratch, so the DP re-sends its verdict.
	 */
	if (c->window_hidden) {
		return;
	}
	/*
	 * #3118: likewise while the window (or the texture target) has wholly left
	 * the primary screen (#2247): off it, the session's DP is a windowless one
	 * for that screen after the hand-off, and the wish would turn its lens 3D
	 * over the coverage gate's 2D.
	 */
	const bool primary_gated = c->seg_primary_uncovered;
	if (!primary_gated && InterlockedExchange(&c->zone_reeval_owed, 0) != 0 && c->zone_published) {
		xrt_display_processor_gl_clear_local_zone_mask(c->display_processor);
		c->zone_published = false;
		U_LOG_W(
		    "#2671/#3118 gl: the window is seen again or back on the primary screen - the zone wish is "
		    "re-published from scratch");
	}

	// Screen-anchor the mask: client-area origin in physical screen pixels
	// (the texture target's, ADR-060). No HWND (offscreen) → nothing to
	// anchor to; skip the publish.
	RECT r = {};
	POINT origin = {0, 0};
	{
		uint32_t cw = 0, ch = 0;
		if (!gl_client_geometry(c, &cw, &ch, &origin)) {
			return;
		}
		r.right = (LONG)cw;
		r.bottom = (LONG)ch;
	}

	bool ok = !primary_gated && xrt_display_processor_gl_publish_local_zone_mask(
	                                c->display_processor, tex, mask_w, mask_h, (int32_t)origin.x, (int32_t)origin.y,
	                                (uint32_t)r.right, (uint32_t)r.bottom, c->zone_publish_seq);
	if (ok) {
		c->zone_published = true;
	}
#else
	// macOS GL: no screen-anchor helper on this path yet (Windows-first —
	// comp_gl_window_macos exposes dimensions only, not screen origin);
	// skip the publish. The clear edge above still runs.
	(void)mask_w;
	(void)mask_h;
#endif
}


/*
 *
 * MCP capture helpers
 *
 */

// Read the content region of atlas_texture (tile_columns × view_width by
// tile_rows × view_height — what actually got composited, matching what
// the compositor crops and sends to the DP), flip Y, and write @p path
// as PNG. Caller must have a current GL context.
//
// #1628: reads @ref comp_gl_compositor::capture_src_texture, NOT the renderer
// atlas — on a zero-copy frame those are different textures and the atlas is
// the stale one. @p force_opaque is the #425 alpha stamp; the MCP/atlas-capture
// callers want it (an undefined-alpha PNG renders black), the file-trigger dump
// historically wrote true alpha and keeps doing so.
static bool
gl_compositor_capture_atlas_to_png(struct comp_gl_compositor *c, const char *path, bool force_opaque)
{
	// #542: capture the frame's effective content region (what the passes
	// painted), falling back to the mode layout pre-first-commit.
	uint32_t cap_cols = c->eff_cols > 0 ? c->eff_cols : c->tile_columns;
	uint32_t cap_rows = c->eff_rows > 0 ? c->eff_rows : c->tile_rows;
	uint32_t cap_tile_w = c->eff_tile_w > 0 ? c->eff_tile_w : c->view_width;
	uint32_t cap_tile_h = c->eff_tile_h > 0 ? c->eff_tile_h : c->view_height;
	// Fall back to the atlas for any caller that runs before layer_commit has
	// resolved a source (capture_src_texture is only set there).
	GLuint src_tex = c->capture_src_texture != 0 ? c->capture_src_texture : c->atlas_texture;
	uint32_t src_w = c->capture_src_texture != 0 ? c->capture_src_width : c->atlas_tex_width;
	uint32_t src_h = c->capture_src_texture != 0 ? c->capture_src_height : c->atlas_tex_height;
	if (src_tex == 0 || src_w == 0 || src_h == 0 || cap_cols == 0 || cap_rows == 0 || cap_tile_w == 0 ||
	    cap_tile_h == 0) {
		return false;
	}

	uint32_t content_w = cap_cols * cap_tile_w;
	uint32_t content_h = cap_rows * cap_tile_h;
	if (content_w > src_w)
		content_w = src_w;
	if (content_h > src_h)
		content_h = src_h;

	size_t row_pitch = (size_t)content_w * 4;
	size_t bytes = row_pitch * content_h;
	uint8_t *bottom_up = (uint8_t *)malloc(bytes);
	uint8_t *top_down = (uint8_t *)malloc(bytes);
	if (bottom_up == NULL || top_down == NULL) {
		free(bottom_up);
		free(top_down);
		return false;
	}

	// Attach the capture SOURCE to a temporary read FBO; glReadPixels returns
	// origin-lower-left so we flip Y into top_down.
	GLuint prev_read_fbo = 0;
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, (GLint *)&prev_read_fbo);
	GLuint fbo = 0;
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, src_tex, 0);
	// Renderer renders content into FBO viewport (0, 0, content_w, content_h),
	// which in GL's lower-left origin lands at the bottom of the texture. Read
	// from y=0; the bottom_up→top_down flip below produces a top-down PNG.
	// A zero-copy source needs the identical treatment: the APP also tiled it
	// with glViewport from y=0 up, so the same read + flip yields an upright
	// PNG of exactly what the DP is handed.
	glReadPixels(0, 0, (GLsizei)content_w, (GLsizei)content_h, GL_RGBA, GL_UNSIGNED_BYTE, bottom_up);
	glFinish();
	glBindFramebuffer(GL_READ_FRAMEBUFFER, prev_read_fbo);
	glDeleteFramebuffers(1, &fbo);

	// #2317 P3: the hub's deposit is painted top-down already (D3D row order).
	const bool src_top_down = c->atlas_top_down && src_tex == c->atlas_texture;
	for (uint32_t y = 0; y < content_h; y++) {
		memcpy(top_down + (size_t)y * row_pitch,
		       bottom_up + (size_t)(src_top_down ? y : content_h - 1 - y) * row_pitch, row_pitch);
	}
	free(bottom_up);

	// Swapchain alpha is undefined for display output — force opaque so the
	// PNG doesn't render fully transparent/black (issue #425).
	//
	// DXR_ATLAS_CAPTURE_RAW_ALPHA=1 keeps the atlas's true alpha, which the
	// OpenXR §10.6.2 opaque-cover check has to read back (0 = the fix is
	// missing, 255 = present). Stamping 255 unconditionally made that
	// acceptance leg unable to fail — and left GL unable to be compared
	// against Metal, which already honoured the switch (#1621). Default is
	// unchanged.
	if (force_opaque && !u_image_capture_raw_alpha()) {
		u_image_force_opaque_rgba8(top_down, content_w, content_h, row_pitch);
	}

	bool ok = stbi_write_png(path, (int)content_w, (int)content_h, 4, top_down, (int)row_pitch) != 0;
	free(top_down);
	return ok;
}

// Run the capture readback if the per-frame intent matches @p mode_filter.
// GL atlas is sample-able after either the projection-only loop or the full
// compose pass — same readback function for both modes.
static void
gl_compositor_dispatch_capture(struct comp_gl_compositor *c, uint32_t mode_filter)
{
	if (!u_capture_intent_should_capture(&c->capture_intent, mode_filter)) {
		return;
	}
	bool ok = gl_compositor_capture_atlas_to_png(c, c->capture_intent.path, /*force_opaque=*/true);
	if (ok) {
		U_LOG_I("Atlas captured (mode=%u) to %s",
		        c->capture_intent.mode, c->capture_intent.path);
	} else {
		U_LOG_W("Atlas capture failed (mode=%u path=%s)",
		        c->capture_intent.mode, c->capture_intent.path);
	}
	u_capture_intent_complete(&c->capture_intent, &c->mcp_capture, ok);
}


/*
 *
 * Layer commit — render atlas and present
 *
 */

// Per-frame effective CONTENT layout (#542) — same policy as the D3D11/D3D12
// legs: the content recipe is the ACTIVE MODE's, submissions are clamped to
// it (always-stereo apps submit identical views in a mono mode; zone layers
// carry zone-sized imageRects). The hardware weave-state never clamps
// content — divergence is the hardware-state override
// (xrRequestDisplayModeDXR), under which this layout keeps following the
// mode and the DP keeps weaving.
static void
gl_compute_effective_layout(struct comp_gl_compositor *c)
{
	uint32_t mode_cols = c->tile_columns > 0 ? c->tile_columns : 1;
	uint32_t mode_rows = c->tile_rows > 0 ? c->tile_rows : 1;
	uint32_t mode_tiles = mode_cols * mode_rows;

	uint32_t views = mode_tiles;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_PROJECTION ||
		    c->layer_accum.layers[i].data.type == XRT_LAYER_PROJECTION_DEPTH ||
		    c->layer_accum.layers[i].data.type == XRT_LAYER_ZONE_3D) {
			views = c->layer_accum.layers[i].data.view_count;
			break;
		}
	}
	if (views == 0) {
		views = 1;
	}
	if (views > mode_tiles) {
		views = mode_tiles;
	}
	if (views > XRT_MAX_VIEWS) {
		views = XRT_MAX_VIEWS;
	}

	c->eff_views = views;
	if (views == 1) {
		c->eff_cols = 1;
		c->eff_rows = 1;
		c->eff_tile_w = mode_cols * c->view_width;
		c->eff_tile_h = mode_rows * c->view_height;
	} else {
		c->eff_cols = mode_cols;
		c->eff_rows = mode_rows;
		c->eff_tile_w = c->view_width;
		c->eff_tile_h = c->view_height;
	}
}

#ifdef XRT_OS_WINDOWS
/*!
 * #2247: the session's DP weaves the primary screen, so its lens wish is the
 * session's mode while the window covers the primary and 2D once the window
 * has been off it for the hand-off's 0.5 s dwell
 * (comp_gl_segments_primary_covered); covered again, the session's mode is
 * re-sent at once. Sends @p dp that wish on a coverage edge, or always with @p
 * force (a freshly swapped-in DP). One WARN per edge. Weave thread.
 */
static void
gl_seg_primary_lens(struct comp_gl_compositor *c, struct xrt_display_processor_gl *dp, bool force)
{
	const bool uncovered = !comp_gl_segments_primary_covered(c->segments);
	const bool edge = uncovered != c->seg_primary_uncovered;
	if (!edge && !force) {
		return;
	}
	c->seg_primary_uncovered = uncovered;
	// #2671: and 2D while the window is hidden; the visibility callback restores it.
	const bool want = c->hardware_display_3d && !uncovered && !c->window_hidden;
	if (dp != NULL) {
		xrt_display_processor_gl_request_display_mode(dp, want);
	}
	if (edge && uncovered) {
		// #3118: the primary's zone wish is withheld from now on
		// (gl_sync_zone_mask_to_dp); covered again, it starts from scratch.
		InterlockedExchange(&c->zone_reeval_owed, 1);
	}
	if (edge) {
		U_LOG_W("segments: the window %s the primary screen%s — its lens wish %s%s (#2247)",
		        uncovered ? "has been off" : "is back on", uncovered ? " for 0.5 s" : "", want ? "3D" : "2D",
		        uncovered ? ", its zone wish withheld (#3118)" : "");
	}
}

/*!
 * #2671: the window's visibility changed (tracker thread, at most a few Hz,
 * transitions only). Takes dp_swap_mutex like the app-thread request entry
 * point (comp_gl_compositor_request_display_mode) — the hub's lifetime (a
 * retire swaps it under this lock) and the primary DP are both guarded by it —
 * and never c->mutex, so it cannot wait on a weave. Hidden: the lens wish is
 * 2D; visible: the session's own choice comes back (never a forced 3D).
 */
static void
gl_visibility_changed(void *userdata, bool hidden)
{
	struct comp_gl_compositor *c = (struct comp_gl_compositor *)userdata;
	os_mutex_lock(&c->dp_swap_mutex);
	c->window_hidden = hidden;
	if (hidden) {
		// A published zone wish is withheld from now on (gl_sync_zone_mask_to_dp).
		InterlockedExchange(&c->zone_reeval_owed, 1);
	}
#ifdef XRT_GL_HUB
	if (c->hub.active && c->hub.split != NULL) {
		comp_hub_d3d11_set_window_hidden(c->hub.split, hidden);
		os_mutex_unlock(&c->dp_swap_mutex);
		return;
	}
#endif
	// Seen again: the session's mode first, always. A published zone wish then
	// re-sends its own verdict on the next (from-scratch) publish; a publish
	// the DP accepted but never evaluated must not leave the lens 2D.
	if (c->display_processor != NULL) {
		xrt_display_processor_gl_request_display_mode(
		    c->display_processor, c->session_wants_3d && !c->seg_primary_uncovered && !hidden);
	}
	os_mutex_unlock(&c->dp_swap_mutex);
}

/*!
 * ADR-047 Amendment 2 hook: install @p dp as the session's primary DP (weave
 * thread, c->mutex held, GL context current) and return the previous one for
 * the segment manager to destroy. Re-sends the session-level state a new DP
 * has not seen.
 */
static struct xrt_display_processor_gl *
gl_segments_swap_primary_cb(void *userdata, struct xrt_display_processor_gl *dp)
{
	struct comp_gl_compositor *c = (struct comp_gl_compositor *)userdata;
	os_mutex_lock(&c->dp_swap_mutex);
	struct xrt_display_processor_gl *old = c->display_processor;
	c->display_processor = dp;
	os_mutex_unlock(&c->dp_swap_mutex);
	if (dp != NULL) {
		xrt_display_processor_gl_set_transparent_background(dp, c->transparent_background, false);
		xrt_display_processor_gl_set_shared_texture_present(dp, c->has_shared_texture);
		// #2247: the session's mode, but not on a primary screen the window left.
		gl_seg_primary_lens(c, dp, true);
		if (c->eye_tracking_mode_set) {
			xrt_display_processor_gl_set_eye_tracking_mode(dp, c->eye_tracking_mode);
		}
	}
	// A zone mask published to the old DP is gone with it; the new DP's zone
	// caps are re-queried and the next publish starts fresh.
	c->zone_published = false;
	c->zone_dp_state = 0;
	return old;
}

/*!
 * Multi-screen M6: one metric update of the segment manager for this weave,
 * and the M3 publish of the table it took. Only the plain whole-window weave
 * of the compositor's own atlas segments: not a zero-copy frame (the atlas is
 * the app's texture), not the shared-texture path, not a frame the Local2D /
 * zones / mask composite drew, and not a present target whose size differs
 * from the window's client area (the DComp transit is fixed-size).
 *
 * Caller holds c->mutex and has the GL context current.
 *
 * @return true when this frame takes the split path.
 */
static bool
gl_segments_tick(struct comp_gl_compositor *c, bool eligible, uint32_t present_w, uint32_t present_h)
{
	struct comp_seg_rect win = {0, 0, 0, 0};
	RECT rc;
	POINT origin = {0, 0};
	// Device px: every DisplayXR executable is per-monitor DPI aware (#1201),
	// the same space the screen registry's monitor rects are in.
	const bool have_win = c->hwnd != NULL && GetClientRect(c->hwnd, &rc) && rc.right > 0 && rc.bottom > 0 &&
	                      ClientToScreen(c->hwnd, &origin);
	if (have_win) {
		win.x = origin.x;
		win.y = origin.y;
		win.w = (uint32_t)rc.right;
		win.h = (uint32_t)rc.bottom;
	}

	bool seg_split = false;
	if (eligible && have_win && c->seg_screens != NULL && c->display_processor != NULL && !c->has_shared_texture &&
	    !c->zones_frame && !c->local_2d_last_frame && win.w == present_w && win.h == present_h) {
		if (c->seg_rebuild || c->segments == NULL) {
			// The app thread reads c->segments for eyes (M3): swap under the lock.
			os_mutex_lock(&c->seg_pub_mutex);
			if (c->seg_rebuild) {
				// The home gone from the new list, the window stays with
				// a ready screen instead (ADR-047 A8, #2305).
				comp_gl_segments_destroy_for_rebuild(&c->segments, c->seg_screens);
				c->seg_rebuild = false;
			}
			if (c->segments == NULL) {
				c->segments = comp_gl_segments_create();
				if (c->segments != NULL) {
					// ADR-047 Amendment 2: the window follows the majority
					// screen — sessions with a real window only.
					struct comp_gl_segments_hwnd_hooks hooks = {};
					hooks.hwnd = (void *)c->hwnd;
					hooks.userdata = c;
					hooks.swap_primary = gl_segments_swap_primary_cb;
					hooks.away = &c->seg_away;
					comp_gl_segments_set_hwnd_hooks(c->segments, &hooks);
					comp_gl_segments_set_screens(c->segments, c->seg_screens, c->seg_sys_info,
					                             c->seg_pinned_display_id);
				}
			}
			os_mutex_unlock(&c->seg_pub_mutex);
		}
		if (comp_gl_segments_enabled(c->segments)) {
			const struct comp_seg_rect canvas = {0, 0, win.w, win.h};
			const uint32_t mode_index =
			    (c->xdev != NULL && c->xdev->hmd != NULL) ? c->xdev->hmd->active_rendering_mode_index : 0;
			seg_split = comp_gl_segments_update(c->segments, &win, &canvas, mode_index);
			// Every segment DP follows the session's 2D/3D mode on the
			// screens the window covers, 2D on one it left (#2247) or on one
			// where the window's part is hidden (#2671).
			comp_gl_segments_set_visibility(c->segments, c->visibility);
			comp_gl_segments_set_display_mode(c->segments, c->hardware_display_3d);
		}
	}
	// #2247: the primary screen's lens follows coverage too. Edges only: a
	// window wholly on the primary never leaves "covered", so this never runs.
	gl_seg_primary_lens(c, c->display_processor, false);

	/*
	 * Multi-screen M3: publish the table this weave took, for the next
	 * xrLocateViews to frame per-segment views from. Nothing is published
	 * (count 0 = one view set) unless the window really is woven per segment.
	 */
	struct xrt_segment_metrics m;
	memset(&m, 0, sizeof(m));
	if (seg_split) {
		const struct comp_seg_rect canvas = {0, 0, win.w, win.h};
		(void)comp_gl_segments_get_metrics(c->segments, &win, &canvas, c->display_processor != NULL, &m);
	}
	/*
	 * ADR-047 Amendment 10: the view size follows the window's screen. Runs
	 * on every tick with a placed window - also the ones that do not split
	 * (zero-copy on the session screen, a frame the split skips) - so the
	 * size follows the window back. Legacy apps never see the table (their
	 * size is the compromise).
	 */
	if (have_win && gl_view_size_on(c) && comp_gl_segments_enabled(c->segments)) {
		const struct comp_seg_rect canvas = {0, 0, win.w, win.h};
		const uint32_t cap_w = c->seg_sys_info != NULL ? c->seg_sys_info->atlas_width_pixels : 0;
		const uint32_t cap_h = c->seg_sys_info != NULL ? c->seg_sys_info->atlas_height_pixels : 0;
		(void)comp_gl_segments_update_view_size(c->segments, &win, &canvas, c->xdev->rendering_modes,
		                                        c->xdev->rendering_mode_count, c->mode_fill_views, cap_w,
		                                        cap_h);
		(void)comp_gl_segments_get_effective_table(c->segments, &m.table);
	}
	os_mutex_lock(&c->seg_pub_mutex);
	(void)comp_segments_publish(&c->seg_pub, &m);
	os_mutex_unlock(&c->seg_pub_mutex);
	return seg_split;
}
#endif // XRT_OS_WINDOWS

/*
 *
 * The GL display processor (factored out of create so a hub refusal or retire
 * can stand it up later with the same calls).
 *
 */

#ifdef XRT_OS_WINDOWS
/*!
 * #2405: drag phase-snap provider for the runtime-owned window — the GL twin
 * of the D3D11 compositor's. Runs on the window thread. The primary DP can be
 * swapped (segments) or created late (hub retire) under dp_swap_mutex, and a
 * vendor DP create may talk to this very window, so the snap only TRIES the
 * lock: a drag step that coincides with a swap goes unsnapped rather than
 * risking a wait on the window thread.
 */
static bool
gl_compositor_snap_window_rect_cb(void *userdata,
                                  int32_t origin_x,
                                  int32_t origin_y,
                                  int32_t target_x,
                                  int32_t target_y,
                                  int32_t *out_x,
                                  int32_t *out_y)
{
	struct comp_gl_compositor *c = (struct comp_gl_compositor *)userdata;
	if (c == NULL || os_mutex_trylock(&c->dp_swap_mutex) != 0) {
		return false;
	}
	bool snapped = c->display_processor != NULL &&
	               xrt_display_processor_gl_snap_window_rect(c->display_processor, origin_x, origin_y, target_x,
	                                                         target_y, out_x, out_y);
	os_mutex_unlock(&c->dp_swap_mutex);
	return snapped;
}
#endif // XRT_OS_WINDOWS

/*!
 * The session-level settings a freshly created primary DP is given.
 * @p client_presents: the app presents the woven texture itself (ADR-060
 * windowless texture DP, as the D3D tiers tell theirs).
 */
static void
gl_dp_session_settings(struct comp_gl_compositor *c, bool client_presents)
{
	(void)u_weave_scope_report(xrt_display_processor_gl_get_weave_scope(c->display_processor), "GL",
	                           /* panel_scoped */ false);
	xrt_display_processor_gl_set_transparent_background(c->display_processor, c->transparent_background,
	                                                    client_presents);
	bool gl_shared_texture_present = false;
#ifdef XRT_OS_WINDOWS
	gl_shared_texture_present = c->has_shared_texture;
#endif
	xrt_display_processor_gl_set_shared_texture_present(c->display_processor, gl_shared_texture_present);
}

#ifdef XRT_OS_WINDOWS
/*!
 * #2725: the texture target's drag snap — the windowless DP's
 * snap_window_rect, on the reference window's thread. Like the own-window
 * snap it only TRIES dp_swap_mutex: a drag step that coincides with a primary
 * DP swap goes unsnapped rather than waiting on the window thread. The snap is
 * destroyed (detached under its exclusive lock) before the DP is.
 */
static bool
gl_tt_drag_snap_cb(void *userdata,
                   int32_t origin_x,
                   int32_t origin_y,
                   int32_t target_x,
                   int32_t target_y,
                   int32_t *out_x,
                   int32_t *out_y)
{
	struct comp_gl_compositor *c = (struct comp_gl_compositor *)userdata;
	if (c == NULL || os_mutex_trylock(&c->dp_swap_mutex) != 0) {
		return false;
	}
	bool snapped = c->display_processor != NULL &&
	               xrt_display_processor_gl_snap_window_rect(c->display_processor, origin_x, origin_y, target_x,
	                                                         target_y, out_x, out_y);
	os_mutex_unlock(&c->dp_swap_mutex);
	return snapped;
}

/*!
 * ADR-060 §6 (#2721): the primary DP of a bound texture session, made
 * WINDOWLESS on the current GL context through the session screen's
 * per-screen factory (window = NULL — the factory the GL segment manager
 * makes its per-screen DPs with). Kept only when the plug-in hints windowless
 * phase for that screen AND the DP declares
 * XRT_DP_SCANOUT_FLAG_PHASE_FROM_PRESENT_ORIGIN — the one rule,
 * comp_dp_make_windowless_gl. Decided once per session.
 */
static bool
gl_tt_make_windowless_dp(struct comp_gl_compositor *c)
{
	const struct xrt_dp_registry_entry *e = c->tt.entry;
	struct xrt_display_processor_gl *dp = NULL;
	const char *why = NULL;
	xrt_result_t ret = XRT_SUCCESS;
	if (!comp_dp_make_windowless_gl(e, &dp, &why, &ret)) {
		if (strcmp(why, COMP_DP_WINDOWLESS_NO_FACTORY) == 0) {
			U_LOG_W(
			    "ADR-060: texture target bound, but the session screen's plug-in has no per-screen GL "
			    "factory");
		} else if (strcmp(why, COMP_DP_WINDOWLESS_NO_HINT) == 0) {
			U_LOG_W(
			    "ADR-060: '%s' does not hint windowless phase for this screen — no windowless texture DP",
			    e->plugin_id);
		} else if (strcmp(why, COMP_DP_WINDOWLESS_REFUSED) == 0) {
			U_LOG_W("ADR-060: windowless texture DP refused by '%s' (error %d)", e->plugin_id, (int)ret);
		} else {
			U_LOG_W("ADR-060: '%s' GL DP does not declare PHASE_FROM_PRESENT_ORIGIN — destroyed",
			        e->plugin_id);
		}
		return false;
	}
	c->display_processor = dp;
	c->tt.windowless = true;
	c->tt.panel_left = e->screen_left;
	c->tt.panel_top = e->screen_top;
	gl_dp_session_settings(c, true);
	U_LOG_W(
	    "ADR-060: texture target bound — WINDOWLESS primary GL DP from '%s' (screen at %d,%d %ux%u), phased from "
	    "the target's present origin; the reference window %p is read, never handed to the vendor",
	    e->plugin_id, e->screen_left, e->screen_top, e->pixel_width, e->pixel_height, c->tt.frame.ref);
	// #2725: frames are woven for where the target IS and presented by the
	// app later, so a drag must keep the window on the weave's phase lattice.
	// Only a DP with the slot is armed: any other leaves the window free.
	if (XRT_DP_HAS_SLOT(dp, snap_window_rect) && dp->snap_window_rect != NULL) {
		c->tt.drag_snap = comp_tt_drag_snap_create(c->tt.frame.ref, c->tt.frame.x, c->tt.frame.y,
		                                           gl_tt_drag_snap_cb, c, "gl");
	}
	return true;
}
#endif

static void
gl_create_gl_dp(struct comp_gl_compositor *c, void *dp_factory_gl, void *dp_window, bool quiet_failure)
{
	if (dp_factory_gl == NULL) {
		return;
	}
	xrt_dp_factory_gl_fn_t factory = (xrt_dp_factory_gl_fn_t)dp_factory_gl;
	xrt_result_t dp_ret = factory(dp_window, &c->display_processor);
	if (dp_ret == XRT_SUCCESS && c->display_processor != NULL) {
		U_LOG_W("GL compositor: display processor created via factory");
		// Weave scope, once — see the D3D11 leg. GL output is a window.
		(void)u_weave_scope_report(xrt_display_processor_gl_get_weave_scope(c->display_processor), "GL",
		                           /* panel_scoped */ false);
		// Forward session-level transparency (#573 — chroma-key-free;
		// mirrors the D3D11/D3D12/VK legs). client_presents=false: the DP
		// owns see-through (compose-under-bg from the atlas alpha). The GL
		// compositor's own DComp transparent present (when interop/readback
		// is up) is independent and blends the live desktop into the fully
		// transparent border. No-op on DPs without the slot (e.g.
		// sim_display, which preserves alpha natively).
		xrt_display_processor_gl_set_transparent_background(c->display_processor, c->transparent_background,
		                                                    false);

		// #68: tell the DP whether the app self-presents only the canvas
		// (texture app) vs the runtime presenting the full target (handle).
		// has_shared_texture is Windows-only (WGL_NV_DX_interop2); on other
		// platforms GL has no shared-texture present → always false.
		bool gl_shared_texture_present = false;
#ifdef XRT_OS_WINDOWS
		gl_shared_texture_present = c->has_shared_texture;
#endif
		xrt_display_processor_gl_set_shared_texture_present(c->display_processor, gl_shared_texture_present);
	} else {
		if (!quiet_failure) {
			U_LOG_W("GL compositor: display processor factory returned %d, using built-in shaders", dp_ret);
		}
		c->display_processor = NULL;
	}
}

#ifdef XRT_OS_WINDOWS
//! The native GL leg's ONE `weave placement:` line: no split, rung 2 (#918 Phase 3).
static void
gl_log_weave_placement_native(struct comp_gl_compositor *c,
                              struct xrt_device *xdev,
                              int32_t display_screen_left,
                              int32_t display_screen_top)
{
	const uint32_t pw = (xdev != NULL && xdev->hmd != NULL) ? xdev->hmd->screens[0].w_pixels : 0;
	const uint32_t ph = (xdev != NULL && xdev->hmd != NULL) ? xdev->hmd->screens[0].h_pixels : 0;
	uint64_t gl_packed_luid = 0;
	if (c->gl_context_luid_valid) {
		memcpy(&gl_packed_luid, &c->gl_context_luid, sizeof(gl_packed_luid));
	}
	d3d_log_weave_placement(gl_packed_luid, display_screen_left, display_screen_top, pw, ph,
	                        /* split_active */ false, COMP_SPLIT_REASON_API_UNSUPPORTED);
}
#endif

#ifdef XRT_GL_HUB
/*
 *
 * #2317 P3: the OpenGL shim onto the D3D11 hub — the default, under the D3D11
 * tier's DXR_HUB policy (@ref gl_hub_policy; `DXR_HUB=0` is the kill switch).
 *
 * The D3D11 tier's P1b shim with a GL producer. Stage A1 (at create, before the
 * GL display processor would exist) decides and stands the hub up on the
 * scanout adapter: its D3D11 device, the D3D11 display processor bound to the
 * app's HWND, its swapchain. Stage A2 (once the atlas dims are known) creates
 * the deposit (comp_gl_deposit) on the GL context's adapter and wires the
 * ingress: DIRECT when the hub's device is on that same adapter, comp_xbridge
 * across adapters. A refusal at any rung is just the native GL leg; a frame the
 * hub cannot carry (planes) retires it for the rest of the session.
 *
 */

/*!
 * Stage A's input: the one builder the session create (gl_hub_stage_a1) and
 * the #3118 re-home (gl_hub_rehome_locked) share, so the two can never ask
 * for different hubs. Reads the inputs Stage A1 kept in @ref comp_gl_compositor::hub.
 */
static void
gl_hub_fill_info(struct comp_gl_compositor *c,
                 struct xrt_device *xdev,
                 uint64_t render_packed_luid,
                 struct comp_hub_d3d11_info *out)
{
	*out = {};
	out->xdev = xdev;
	out->hwnd = c->hwnd;
	out->dp_factory_d3d11 = c->hub.dp_factory_d3d11;
	out->has_shared_texture = false;
	out->transparent_background = false;
	// The gate this bool exists for is Vulkan's; the GL deposit's sync is a
	// shared D3D11 fence (memory_object) or the interop lock.
	out->app_timeline_semaphores = true;
	out->render_packed_luid = render_packed_luid;
	out->display_screen_left = c->hub.screen_left;
	out->display_screen_top = c->hub.screen_top;
	out->preferred_width = GL_DEFAULT_WIDTH;
	out->preferred_height = GL_DEFAULT_HEIGHT;
	{
		RECT rc;
		if (GetClientRect(c->hwnd, &rc) && rc.right > rc.left && rc.bottom > rc.top) {
			out->preferred_width = (uint32_t)(rc.right - rc.left);
			out->preferred_height = (uint32_t)(rc.bottom - rc.top);
		}
	}
	// One texture for the deposit's life, rewritten only after the hub's
	// back-fence: the D3D11 tier's stable-atlas shape.
	out->stable_atlas = true;
	// #3118: created on the adapter of the window's screen (the head panel's
	// when the window is on it), and moved with the window (gl_hub_rehome_locked).
	out->follow_window_screen = true;
}

/*!
 * Stage A1. GL context current. NULL = the hub is up (Stage A2 still owed),
 * else the reason token for `hub placement: hub=0 reason=`. On NULL,
 * @p out_adapter holds an AddRef'd adapter the caller hands to Stage A2.
 */
static const char *
gl_hub_stage_a1(struct comp_gl_compositor *c,
                struct xrt_device *xdev,
                void *dp_factory_d3d11,
                bool transparent_background,
                int32_t display_screen_left,
                int32_t display_screen_top,
                struct gl_interop_adapter *out_adapter)
{
	if (!gl_hub_allowed()) {
		return COMP_HUB_REASON_DISABLED_BY_ENV;
	}
	if (c->hwnd == NULL) {
		return COMP_SPLIT_REASON_NO_HWND;
	}
	if (c->owns_window) {
		return COMP_HUB_REASON_HOSTED_WINDOW;
	}
	if (transparent_background) {
		// DComp / compose-under transparency stays on the native GL leg.
		return COMP_HUB_REASON_TRANSPARENT;
	}
	if (glClipControl == NULL) {
		return COMP_HUB_REASON_GL_NO_CLIP_CONTROL;
	}

	/*
	 * ADR-037 §5: GL cannot be TOLD which adapter to use, so the shim READS the
	 * one the context landed on and puts the deposit there. A §2 fallback answer
	 * is not the GL adapter — it is a guess, and the shim never guesses.
	 */
	*out_adapter = gl_resolve_interop_adapter(c, "D3D11 hub deposit");
	if (out_adapter->adapter == NULL || strstr(out_adapter->provenance, "fallback") != NULL) {
		if (out_adapter->adapter != NULL) {
			out_adapter->adapter->Release();
			out_adapter->adapter = NULL;
		}
		return COMP_HUB_REASON_GL_NO_LUID;
	}
	gl_log_interop_placement(c, "D3D11 hub deposit", out_adapter);
	const uint64_t render_packed_luid =
	    ((uint64_t)(uint32_t)out_adapter->luid.HighPart << 32) | (uint64_t)(uint32_t)out_adapter->luid.LowPart;

	c->hub.dp_factory_d3d11 = dp_factory_d3d11;
	c->hub.screen_left = display_screen_left;
	c->hub.screen_top = display_screen_top;
	struct comp_hub_d3d11_info si = {};
	gl_hub_fill_info(c, xdev, render_packed_luid, &si);

	const char *short_reason = NULL;
	if (comp_hub_d3d11_stage_a(&si, &c->hub.split, &short_reason) != XRT_SUCCESS || c->hub.split == NULL) {
		c->hub.split = NULL;
		out_adapter->adapter->Release();
		out_adapter->adapter = NULL;
		return short_reason != NULL ? short_reason : COMP_SPLIT_REASON_STAGE_A_FAILED;
	}
	c->hub.active = true;
	c->hub.engaged = true;
	c->hub.want_3d = true;
	// ADR-061 arm 2: no share tap for GL (its atlas orientation is not the hub's to know).
	comp_hub_d3d11_decline_share_tap(c->hub.split, XRT_APP_SHARE_UNAVAILABLE_UNSUPPORTED_API);
	return NULL;
}

/*!
 * Wire the hub to the deposit (DIRECT on one adapter, comp_xbridge across
 * adapters) and hand it the display period. The one sequence the session
 * create (gl_hub_stage_a2) and the #3118 re-home (gl_hub_rehome_locked)
 * share. The deposit is this tier's (on the GL context's adapter, bound to
 * the GL context) and is never rebuilt by either. NULL, else the reason token.
 */
static const char *
gl_hub_wire(struct comp_gl_compositor *c)
{
	struct comp_hub_d3d11_handoff h = {};
	comp_gl_deposit_fill_handoff(c->hub.dep, &h);
	if (!comp_hub_d3d11_wire_bridge(c->hub.split, &h)) {
		return COMP_HUB_REASON_WIRE_FAILED;
	}
	const float hz = comp_display_refresh_hz_win(c->hwnd);
	comp_hub_d3d11_set_display_period(c->hub.split, (uint64_t)(U_TIME_1S_IN_NS / (hz > 1.0f ? hz : 60.0f)));
	return NULL;
}

/*!
 * Stage A2: the deposit and the ingress, once the atlas dims are known. GL
 * context current. Releases @p adapter. On failure the hub is destroyed
 * (nothing has presented, so a destroy, not a retire) and the caller takes the
 * native leg.
 */
static const char *
gl_hub_stage_a2(struct comp_gl_compositor *c, struct gl_interop_adapter *adapter)
{
	struct comp_gl_deposit_info di = {};
	di.dxgi_adapter = adapter->adapter;
	di.luid_exact = adapter->confirmed_same_as_gl;
	c->hub.luid_exact = di.luid_exact;
	di.width = c->atlas_tex_width;
	di.height = c->atlas_tex_height;
	const char *why = comp_gl_deposit_create(&di, &c->hub.dep);
	adapter->adapter->Release();
	adapter->adapter = NULL;
	if (why == NULL) {
		why = gl_hub_wire(c);
	}
	if (why != NULL) {
		comp_hub_d3d11_destroy(&c->hub.split);
		comp_gl_deposit_destroy(&c->hub.dep);
		c->hub.active = false;
		return why;
	}

	// The atlas IS the deposit from here on (zero copies).
	c->hub.native_atlas = c->atlas_texture;
	c->atlas_texture = comp_gl_deposit_gl_texture(c->hub.dep);
	return NULL;
}

/*!
 * After a retire the GL display processor is OWED until its factory succeeds:
 * the vendor's GL weaver for this HWND can refuse for a moment after the hub's
 * D3D11 weaver was released (measured: Leia SR srCreateWeaverGL returned
 * SR_ERROR_RUNTIME_FAILURE ~85 ms after the D3D11 weaver's reaper ran). Tried
 * at the retire and then every @ref GL_HUB_DP_RETRY_FRAMES frames; meanwhile
 * the native leg presents NOTHING (@ref gl_hub_hold_frame), so the panel
 * holds the last hub-woven frame instead of an unwoven atlas. After
 * @ref GL_HUB_DP_GIVE_UP_FRAMES frames it gives up and the native leg runs
 * without a DP (the pre-existing no-plug-in behaviour), logged once. Caller
 * holds c->mutex with the GL context current.
 */
#define GL_HUB_DP_RETRY_FRAMES 15
#define GL_HUB_DP_GIVE_UP_FRAMES 600
static void
gl_hub_retry_dp(struct comp_gl_compositor *c)
{
	if (!c->hub.dp_owed || (c->hub.dp_owed_frames % GL_HUB_DP_RETRY_FRAMES) != 0) {
		return;
	}
	c->hub.dp_attempts++;
	os_mutex_lock(&c->dp_swap_mutex);
	gl_create_gl_dp(c, c->hub.dp_factory_gl, c->hub.dp_window, /*quiet_failure=*/true);
	if (c->display_processor != NULL) {
		// The fresh DP has seen none of the session's state (#2247/#2671: not
		// on a primary the window left, nor while the window is hidden).
		xrt_display_processor_gl_request_display_mode(
		    c->display_processor, c->hub.want_3d && !c->seg_primary_uncovered && !c->window_hidden);
		if (c->eye_tracking_mode_set) {
			xrt_display_processor_gl_set_eye_tracking_mode(c->display_processor, c->eye_tracking_mode);
		}
	}
	os_mutex_unlock(&c->dp_swap_mutex);
	if (c->display_processor != NULL) {
		c->hub.dp_owed = false;
		U_LOG_W(
		    "#2317 GL hub retire: GL display processor created on attempt %u — %u app frame(s) were held "
		    "(not presented) while it was owed",
		    c->hub.dp_attempts, c->hub.dp_owed_frames);
	} else if (c->hub.dp_owed_frames >= GL_HUB_DP_GIVE_UP_FRAMES) {
		c->hub.dp_owed = false;
		U_LOG_W(
		    "#2317 GL hub retire: no GL display processor after %u attempts / %u held frames — the native leg "
		    "presents without a weaver from here on",
		    c->hub.dp_attempts, c->hub.dp_owed_frames);
	}
}

//! A frame while the GL DP is owed: present nothing (the panel keeps the last
//! hub-woven frame), stay disarmed. Logged once per retire.
static void
gl_hub_hold_frame(struct comp_gl_compositor *c)
{
	if (c->hub.dp_owed_frames == 0) {
		U_LOG_W(
		    "#2317 GL hub retire: the GL display processor is not ready yet — holding the last hub-woven "
		    "frame (no unwoven present) until it is");
	}
	c->hub.dp_owed_frames++;
	c->repaint.armed = false;
}

/*!
 * Mid-session RETIRE: the hub's RETIRED + `weave placement: CHANGED` lines,
 * the deposit freed, the GL atlas and the GL display processor back. Caller
 * holds c->mutex with the GL context current; the frame that triggered it is
 * then composed natively. @p token is the reason
 * (@ref COMP_HUB_REASON_PLANES_UNSUPPORTED_GL: a frame carried 2D planes;
 * @ref COMP_HUB_REASON_GL_REHOME_FAILED: a live re-home failed on both
 * adapters, #3118) and @p why its prose.
 */
static void
gl_hub_retire(struct comp_gl_compositor *c, const char *token, const char *why)
{
	U_LOG_W(
	    "hub placement: CHANGED hub=0 reason=%s — %s; the GL compositor's own legs take over for the rest of "
	    "the session (#2317 P3)",
	    token, why);

	os_mutex_lock(&c->dp_swap_mutex);
	comp_hub_d3d11_retire(&c->hub.split, why, token);
	c->hub.split = NULL;
	c->hub.active = false;
	os_mutex_unlock(&c->dp_swap_mutex);

	comp_gl_deposit_destroy(&c->hub.dep);
	c->atlas_texture = c->hub.native_atlas;
	c->hub.native_atlas = 0;
	c->repaint.armed = false;
	c->hub.log_first_native_present = true;
	if (c->hub.capture.pending) {
		u_capture_intent_complete(&c->hub.capture, &c->mcp_capture, false);
	}

	c->hub.dp_owed = c->hub.dp_factory_gl != NULL;
	c->hub.dp_owed_frames = 0;
	c->hub.dp_attempts = 0;
	gl_hub_retry_dp(c);
}

/*!
 * The session's ONE `hub placement: hub=1 …` line, plus the `weave placement:`
 * line with the hub's answer (the weave is on the hub's device).
 */
static void
gl_hub_log_placement(struct comp_gl_compositor *c,
                     struct xrt_device *xdev,
                     int32_t display_screen_left,
                     int32_t display_screen_top)
{
	struct comp_hub_d3d11_handoff h = {};
	comp_gl_deposit_fill_handoff(c->hub.dep, &h);
	IDXGIAdapter *ra = (IDXGIAdapter *)h.dxgi_adapter;
	DXGI_ADAPTER_DESC rdesc = {};
	if (ra != NULL) {
		ra->GetDesc(&rdesc);
	}
	const uint64_t hl = comp_hub_d3d11_get_hub_luid(c->hub.split);
	const char *ir = comp_hub_d3d11_ingress_reason(c->hub.split);
	const char *mr = comp_gl_deposit_import_reason(c->hub.dep);
	U_LOG_W(
	    "hub placement: hub=1 render=%08lx:%08lx hub_dev=%08lx:%08lx ingress=%s%s%s home=%s import=%s%s%s sync=%s "
	    "luid=%s "
	    "— weave/present on the D3D11 hub's own device, the GL atlas in a D3D11 deposit on the GL adapter "
	    "(#2317 P3; %s)",
	    (unsigned long)rdesc.AdapterLuid.HighPart, (unsigned long)rdesc.AdapterLuid.LowPart,
	    (unsigned long)(uint32_t)(hl >> 32), (unsigned long)(uint32_t)hl,
	    comp_hub_d3d11_is_direct(c->hub.split) ? "direct" : "xbridge", ir != NULL ? " ingress_reason=" : "",
	    ir != NULL ? ir : "", comp_hub_d3d11_get_home(c->hub.split), comp_gl_deposit_import_name(c->hub.dep),
	    mr != NULL ? " import_reason=" : "", mr != NULL ? mr : "", comp_gl_deposit_sync_name(c->hub.dep),
	    c->hub.luid_exact ? "exact" : "heuristic",
	    // No other `hub=<digit>` in this line: the leading field is a parse
	    // target (the D3D11 tier's wording).
	    gl_hub_policy() == COMP_SPLIT_GATE_SETTING_FORCED ? "forced by the DXR_HUB env var"
	                                                      : "the default; the DXR_HUB env var at 0 kills it");

	uint64_t render_packed_luid = 0;
	memcpy(&render_packed_luid, &rdesc.AdapterLuid, sizeof(render_packed_luid));
	const uint32_t pw = (xdev != NULL && xdev->hmd != NULL) ? xdev->hmd->screens[0].w_pixels : 0;
	const uint32_t ph = (xdev != NULL && xdev->hmd != NULL) ? xdev->hmd->screens[0].h_pixels : 0;
	d3d_log_weave_placement(render_packed_luid, display_screen_left, display_screen_top, pw, ph,
	                        /* split_active */ true, NULL);
}

/*!
 * #3118: move the hub to the adapter that scans out the window's screen, when
 * the hub asks for it (comp_hub_d3d11_rehome_wanted: the window's majority
 * screen has been on another adapter for the dwell, not mid-drag).
 *
 * In layer_commit, under c->mutex (the repaint loop takes it for its replay)
 * with this compositor's GL context current, after the retire check and
 * before the atlas pass writes the deposit. The deposit is NOT rebuilt: it is
 * a D3D11 texture on the GL context's own adapter, imported into this GL
 * context, and it has no tie to the hub's device beyond the handoff the
 * wiring re-reads. So the move is the D3D11 tier's: queue and submit the
 * GPU-side wait for the old hub's last read on the deposit's context (the next
 * atlas write is ordered behind it in that stream), move the hub in place under
 * dp_swap_mutex (the app-thread entry points take it), re-run the create's
 * wiring, print the placement line. A failed move falls back to the previous
 * adapter (latched: never asked again), and if that fails too, to the GL
 * compositor's own legs through the retire.
 */
static void
gl_hub_rehome_locked(struct comp_gl_compositor *c)
{
	uint64_t to = 0;
	if (!c->hub.active || c->hub.split == NULL || c->hub.dep == NULL ||
	    !comp_hub_d3d11_rehome_wanted(c->hub.split, &to)) {
		return;
	}
	struct comp_hub_d3d11_info si = {};
	gl_hub_fill_info(c, c->xdev, comp_hub_d3d11_get_render_luid(c->hub.split), &si);

	// Order the next atlas write after the old hub's last read, and submit
	// that wait while the fence it waits on is alive (as the D3D11 tier).
	comp_hub_d3d11_pre_render(c->hub.split);
	comp_gl_deposit_flush(c->hub.dep);

	os_mutex_lock(&c->dp_swap_mutex);
	enum comp_hub_d3d11_rehome_result r = comp_hub_d3d11_rehome(c->hub.split, &si, to);
	os_mutex_unlock(&c->dp_swap_mutex);
	if (r == COMP_HUB_D3D11_REHOME_BUSY || r == COMP_HUB_D3D11_REHOME_DECLINED) {
		return; // nothing changed
	}
	c->repaint.armed = false; // the new chain has no frame to replay yet
	bool ok = r != COMP_HUB_D3D11_REHOME_LOST && gl_hub_wire(c) == NULL;
	if (!ok && r == COMP_HUB_D3D11_REHOME_TARGET) {
		os_mutex_lock(&c->dp_swap_mutex);
		r = comp_hub_d3d11_rehome_fallback(c->hub.split, &si);
		os_mutex_unlock(&c->dp_swap_mutex);
		ok = r == COMP_HUB_D3D11_REHOME_PREVIOUS && gl_hub_wire(c) == NULL;
	}
	if (!ok) {
		gl_hub_retire(c, COMP_HUB_REASON_GL_REHOME_FAILED,
		              "the D3D11 hub could not move to the window's screen's adapter, nor come back on "
		              "the one it came from (#3118)");
		return;
	}
	os_mutex_lock(&c->dp_swap_mutex);
	comp_hub_d3d11_rehome_finish(c->hub.split);
	os_mutex_unlock(&c->dp_swap_mutex);
	gl_hub_log_placement(c, c->xdev, c->hub.screen_left, c->hub.screen_top);
}

//! The atlas pass is about to paint the deposit: order it after the hub's last
//! read and turn the top-down painting on. Caller holds c->mutex, GL current.
static void
gl_hub_begin_atlas(struct comp_gl_compositor *c)
{
	comp_gl_deposit_begin(c->hub.dep, c->hub.split);
	const uint32_t rows = c->eff_rows > 0 ? c->eff_rows : c->tile_rows;
	const uint32_t tile_h = c->eff_tile_h > 0 ? c->eff_tile_h : c->view_height;
	c->atlas_flip_h = (GLint)(rows * tile_h);
	c->atlas_top_down = true;
	glClipControl(GL_UPPER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
}

/*!
 * The app frame under the hub: publish the deposit, weave + present on the hub,
 * arm the replay. Caller holds c->mutex with the GL context current, after the
 * atlas pass and every GL read of the atlas this frame.
 */
static void
gl_hub_commit(struct comp_gl_compositor *c, const struct comp_segments_content *seg_content)
{
	struct comp_hub_d3d11_handoff h = {};
	const uint32_t cols = c->eff_cols > 0 ? c->eff_cols : c->tile_columns;
	const uint32_t rows = c->eff_rows > 0 ? c->eff_rows : c->tile_rows;
	const uint32_t tile_w = c->eff_tile_w > 0 ? c->eff_tile_w : c->view_width;
	const uint32_t tile_h = c->eff_tile_h > 0 ? c->eff_tile_h : c->view_height;
	comp_gl_deposit_end(c->hub.dep, comp_hub_d3d11_is_direct(c->hub.split), cols * tile_w, rows * tile_h, &h);

	// The hub's swapchain IS the resize path while it is up (#1178).
	RECT rc;
	if (GetClientRect(c->hwnd, &rc) && rc.right > rc.left && rc.bottom > rc.top) {
		comp_hub_d3d11_resize_target(c->hub.split, (uint32_t)(rc.right - rc.left),
		                             (uint32_t)(rc.bottom - rc.top));
	}

	comp_hub_d3d11_stage_segment_content(c->hub.split, seg_content);
	comp_hub_d3d11_submit_atlas(c->hub.split, &h, cols, rows, tile_w, tile_h);

	// #2327: THIS frame's own promise (its xrEndFrame displayTime).
	comp_hub_d3d11_set_predicted_display_time(c->hub.split, c->layer_accum.data.display_time_ns > 0
	                                                            ? (uint64_t)c->layer_accum.data.display_time_ns
	                                                            : c->hub.last_display_time_ns);

	// #2342 P2c: one consumer per trigger. A projection-only intent still
	// pending here (the native point did not take it) goes to the hub too.
	if (c->capture_intent.pending && c->capture_intent.mode == MCP_CAPTURE_MODE_PROJECTION_ONLY &&
	    !c->hub.capture.pending) {
		c->hub.capture = c->capture_intent;
		c->capture_intent.pending = false;
	}
	if (c->hub.capture.pending) {
		char woven[MCP_CAPTURE_PATH_MAX + 16];
		u_capture_intent_sibling_path(c->hub.capture.path, ".woven", woven, sizeof(woven));
		comp_hub_d3d11_capture_arm(c->hub.split, c->hub.capture.mode == MCP_CAPTURE_MODE_PROJECTION_ONLY,
		                           c->hub.capture.path, woven);
	}

	/*
	 * ADR-062 D3 (tier 2): hidden on every screen. The atlas was handed over
	 * (the hub keeps it); nothing is woven or presented, the hub paces this
	 * frame on the panel's grid, and the replay stays armed so the hub's
	 * first repaint after the window is seen again re-weaves it. A pending
	 * capture is answered from the atlas by the frame path's own dispatch.
	 */
	if (comp_hub_d3d11_hidden_skip(c->hub.split, /*pace=*/true)) {
		c->repaint.armed = true;
		// A capture handed to the hub for this frame comes back: nothing is
		// woven, the tier's own atlas capture answers it.
		if (c->hub.capture.pending && !c->capture_intent.pending) {
			c->capture_intent = c->hub.capture;
			c->hub.capture.pending = false;
		}
		if (c->capture_intent.pending) {
			U_LOG_W("ADR-062 gl: capture while the window is hidden on every screen - the atlas only (no "
			        "weave runs while hidden)");
		}
		return;
	}
	// The GL leg hands its DP no canvas (zeros = the full window); so does this.
	const struct xrt_rect cv = {};
	const bool wove = comp_hub_d3d11_weave_and_present(c->hub.split, /*is_repaint=*/false, &cv);
	{
		bool cap_ok = false;
		if (comp_hub_d3d11_capture_take(c->hub.split, &cap_ok) && c->hub.capture.pending) {
			u_capture_intent_complete(&c->hub.capture, &c->mcp_capture, cap_ok);
		}
	}

	// #868: arm the replay; a frame that wove nothing keeps the panel's last
	// woven frame and stays disarmed.
	c->repaint.armed = wove;
	if (wove) {
		c->repaint.last_app_frame_ns = os_monotonic_get_ns();
		u_repaint_gate_on_app_frame(&c->repaint.gate, c->repaint.last_app_frame_ns);
	}
	comp_hub_d3d11_render_diag(c->hub.split);
}
#endif // XRT_GL_HUB

/*!
 * #868 / #875: bind the present target, run the masked composite (or the plain
 * weave), and present. Shared by the app frame and the repaint replay.
 *
 * Caller MUST hold c->mutex AND have c->hglrc current on this thread. A WGL
 * context lives on one thread at a time, so the repaint claims it in the gap
 * the frame path leaves after releasing it.
 *
 * `atlas_for_present` is compositor-owned on every path a repaint can run
 * (repaints are not armed for zero-copy, where the atlas IS the app's texture).
 * The one app-owned read in the composite — the Local2D flatten — is the #875
 * deposit half and is skipped here via reuse_twod; see gl_composite_local_2d.
 */
#ifdef XRT_OS_WINDOWS
/*!
 * ADR-062 D3 (tier 2), the own legs: skip this present? With @p pace (an app
 * frame) the skipped frame is slept onto the panel's period grid, as its
 * SwapBuffers would have paced it. Under c->mutex.
 */
static bool
gl_t2_skip(struct comp_gl_compositor *c, bool pace)
{
	uint64_t period = 0;
	if (pace && u_window_visibility_hidden_everywhere(c->visibility)) {
		const float hz = comp_display_refresh_hz_win(c->hwnd);
		period = hz > 1.0f ? (uint64_t)(1e9 / hz) : 0;
	}
	const bool skip = u_window_visibility_skip_step(&c->t2, c->visibility, "gl", period);
	if (skip && pace && c->capture_intent.pending) {
		U_LOG_W("ADR-062 gl: capture while the window is hidden on every screen - the atlas only (no weave "
		        "runs while hidden)");
	}
	return skip;
}
#endif

static void
gl_window_present(struct comp_gl_compositor *c, GLuint atlas_for_present, float dt, bool is_repaint)
{
#ifdef XRT_OS_WINDOWS
	// ADR-062 D3 (tier 2): hidden on every screen — no weave, no swap. The
	// replay stays armed; its first tick after the window is seen again
	// re-weaves the retained atlas.
	if (is_repaint ? u_window_visibility_hidden_everywhere(c->visibility) : gl_t2_skip(c, true)) {
		if (!is_repaint && c->owns_window && c->own_window != NULL) {
			comp_d3d11_window_signal_paint_done(c->own_window);
		}
		return;
	}
#endif
	// Normal window mode: present to screen
	// Use actual window backing dimensions
	uint32_t present_w = c->tile_columns * c->view_width;
	uint32_t present_h = c->tile_rows * c->view_height;
#ifdef XRT_OS_WINDOWS
	if (c->hwnd != NULL) {
		RECT rc;
		if (GetClientRect(c->hwnd, &rc)) {
			uint32_t ww = (uint32_t)(rc.right - rc.left);
			uint32_t wh = (uint32_t)(rc.bottom - rc.top);
			if (ww > 0 && wh > 0) {
				present_w = ww;
				present_h = wh;
			}
		}
	}
#elif defined(__APPLE__)
	comp_gl_window_macos_get_dimensions(c->macos_window, &present_w, &present_h);
#endif

	// Bind the present target. Default WGL path: FBO 0 (window default
	// framebuffer). Transparent (DComp) path: lock the off-screen interop
	// transit texture and bind its FBO — the DP weaves into it, then the
	// D3D11 blit + Present below copies it to the DComp back buffer.
#ifdef XRT_OS_WINDOWS
	if (c->dcomp_active) {
		// The transit texture is fixed-size; resize isn't supported yet
		// (deferred follow-up). Clamp present dims to the setup dims.
		if (present_w != c->dcomp_present_w || present_h != c->dcomp_present_h) {
			present_w = c->dcomp_present_w;
			present_h = c->dcomp_present_h;
		}
		c->pfn_wglDXLockObjectsNV(c->dcomp_dx_interop_device, 1, &c->dcomp_transit_iop);
		glBindFramebuffer(GL_FRAMEBUFFER, c->dcomp_transit_fbo);
	} else
#endif
	{
#ifdef XRT_OS_WINDOWS
		if (c->dcomp_readback_active) {
			// No-interop readback path: weave into a dedicated RGBA FBO (NOT
			// FBO 0, whose default framebuffer drops alpha → opaque-black
			// holes). Source texture is fixed-size, so clamp present dims.
			if (present_w != c->dcomp_present_w || present_h != c->dcomp_present_h) {
				present_w = c->dcomp_present_w;
				present_h = c->dcomp_present_h;
			}
			glBindFramebuffer(GL_FRAMEBUFFER, c->dcomp_readback_gl_fbo);
		} else
#endif
		{
			glBindFramebuffer(GL_FRAMEBUFFER, 0);
		}
	}

	if (c->display_processor != NULL) {
		// #439 Phase 3: when this frame carries Local2D layers or an
		// active submitted mask, run the post-weave masked composite
		// (DP weaves into weave_tex, then lerp M*weave+(1-M)*twod into the
		// present target). Otherwise the DP weaves straight to it — the
		// pre-Phase-3 path, byte-identical.
		//
		// The masked composite must lerp into the FBO bound just above —
		// the off-screen DComp transit FBO on the transparent path, the
		// readback FBO on the no-interop path, or FBO 0 (the window) on the
		// opaque path. Passing a hardcoded 0 here was only accidentally
		// correct for the opaque path: on the transparent DComp path it
		// wrote the zones composite into the window default framebuffer
		// (invisible on a WS_EX_NOREDIRECTIONBITMAP window) while the DComp
		// present blitted the still-stale transit FBO — a static on-screen
		// image even as the app submitted fresh frames (#613). The plain
		// projection path (gl_crop_and_process_dp) already weaves into the
		// bound FBO, which is why a non-zones transparent GL window animated.
		GLint present_target_fbo = 0;
		glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &present_target_fbo);
		/*
		 * #868 diag: when the composite declines, the caller falls back to the
		 * PLAIN weave — which drops the 2D band entirely. That presents as a
		 * black 2D zone with no error logged anywhere, and it is the one thing
		 * never checked on GL. Count both outcomes per weave kind.
		 */
		const bool composited = gl_composite_local_2d(c, atlas_for_present,
		                                              (GLuint)present_target_fbo, present_w,
		                                              present_h, /*reuse_twod=*/is_repaint);
		{
			static uint64_t app_ok = 0, app_no = 0, rp_ok = 0, rp_no = 0;
			if (is_repaint) {
				composited ? rp_ok++ : rp_no++;
			} else {
				composited ? app_ok++ : app_no++;
			}
			if (((app_ok + app_no + rp_ok + rp_no) % 240) == 0) {
				U_LOG_W("#868 gl composite: app ok=%llu declined=%llu | repaint ok=%llu declined=%llu",
				        (unsigned long long)app_ok, (unsigned long long)app_no,
				        (unsigned long long)rp_ok, (unsigned long long)rp_no);
			}
		}
		// Multi-screen M6: a window spanning monitors is woven per segment.
		// Ticked on every weave (the DP lifecycle and the M3 publish need
		// every frame), segmented only on the plain weave of our own atlas.
		bool seg_split = false;
#ifdef XRT_OS_WINDOWS
		seg_split =
		    gl_segments_tick(c, !composited && atlas_for_present == c->atlas_texture, present_w, present_h);
#endif
		if (!composited) {
			gl_crop_and_process_dp(c, atlas_for_present, present_w, present_h, seg_split);
		}
	} else {
		// No display processor: simple blit
		glViewport(0, 0, present_w, present_h);
		glUseProgram(c->program_blit);
		GLint loc_rect = glGetUniformLocation(c->program_blit, "u_src_rect");
		float blit_w = (c->atlas_tex_width > 0)
		    ? (float)(c->eff_cols * c->eff_tile_w) / (float)c->atlas_tex_width : 1.0f;
		float blit_h = (c->atlas_tex_height > 0)
		    ? (float)(c->eff_rows * c->eff_tile_h) / (float)c->atlas_tex_height : 1.0f;
		glUniform4f(loc_rect, 0.0f, 0.0f, blit_w, blit_h);
		GLint loc_flip = glGetUniformLocation(c->program_blit, "u_flip_y");
		glUniform1f(loc_flip, 0.0f);

		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, atlas_for_present);
		GLint loc_out_tex = glGetUniformLocation(c->program_blit, "u_texture");
		glUniform1i(loc_out_tex, 0);

		glDrawArrays(GL_TRIANGLES, 0, 3);
	}

	// HUD overlay (post-weave, before swap)
	if (c->owns_window) {
		gl_compositor_render_hud(c, dt, present_w, present_h);
	}

	// Platform-specific swap
#ifdef XRT_OS_WINDOWS
	if (c->dcomp_active) {
		// Transparent path: flush GL writes to the transit texture, release
		// the interop lock, then blit + Present through DComp.
		glFlush();
		c->pfn_wglDXUnlockObjectsNV(c->dcomp_dx_interop_device, 1, &c->dcomp_transit_iop);
		gl_dcomp_present_frame(c);
		// Restore default FBO so other paths see what they expect.
		glBindFramebuffer(GL_FRAMEBUFFER, 0);
	} else if (c->dcomp_readback_active) {
		// No-interop transparent path: the weave is in FBO 0; glReadPixels it,
		// upload to the DYNAMIC texture, then blit + Present through DComp. No
		// SwapBuffers — DComp owns the (WS_EX_NOREDIRECTIONBITMAP) window.
		glFlush();
		gl_dcomp_readback_present_frame(c);
	} else {
#ifdef XRT_GL_HUB
		const BOOL swapped = SwapBuffers(c->hdc);
		if (c->hub.log_first_native_present) {
			// #2317 P3 review: the HWND just came back from the hub's DXGI
			// chain to GL's own presenter; say whether that first present took.
			c->hub.log_first_native_present = false;
			U_LOG_W("#2317 GL hub retire: first native SwapBuffers after the retire %s (GetLastError=%lu)",
			        swapped ? "succeeded" : "FAILED", swapped ? 0ul : (unsigned long)GetLastError());
		}
#else
		SwapBuffers(c->hdc);
#endif
		if (c->owns_window && c->own_window != NULL) {
			comp_d3d11_window_signal_paint_done(c->own_window);
		}
	}
#elif defined(XRT_OS_ANDROID)
	// eglSwapBuffers(c->egl_display, c->egl_surface);
#elif defined(__APPLE__)
	comp_gl_window_macos_swap_buffers(c->macos_window);
#endif
}

/*!
 * #868 repaint loop for GL.
 *
 * Same contract as the other backends, plus one GL-specific rule: a WGL context
 * can be current on at most ONE thread at a time. The frame path makes c->hglrc
 * current and releases it before returning, so between app frames it is current
 * nowhere — this thread claims it, replays, and MUST release it again before
 * dropping the lock, or the app's next frame cannot make it current and the
 * whole compositor wedges.
 */
static void *
gl_repaint_thread(void *ptr)
{
	struct comp_gl_compositor *c = (struct comp_gl_compositor *)ptr;

#ifdef XRT_OS_WINDOWS
	// #1264 S2: real-time-media scheduling for the fill thread.
	u_fill_thread_join_mmcss("gl");
#endif

	while (os_thread_helper_is_running(&c->repaint_thread)) {
		// GL keeps no cached refresh rate; query the window's (cheap, cached
		// inside the helper) and fall back to 60 Hz off-Windows / on failure.
		double hz = 60.0;
#ifdef XRT_OS_WINDOWS
		const float win_hz = comp_display_refresh_hz_win(c->hwnd);
		if (win_hz > 1.0f) {
			hz = (double)win_hz;
		}
		// #3118: under the hub, the period it follows (gated by the adapter).
		const uint64_t hub_ns = gl_hub_period_ns(c);
		if (hub_ns != 0) {
			hz = (double)U_TIME_1S_IN_NS / (double)hub_ns;
		}
#endif
		const uint64_t period_ns = (uint64_t)(U_TIME_1S_IN_NS / hz);

		// #1257 partition: with a known fill schedule the window segments
		// are only a few ms wide, so tick fine enough to land in them.
		os_nanosleep((int64_t)((c->repaint.partition.next_release_ns != 0) ? period_ns / 12
		                                                                   : period_ns / 4));
		if (!os_thread_helper_is_running(&c->repaint_thread)) {
			break;
		}
		c->repaint.ticks++;

		if (c->repaint.force == 1 && (c->repaint.ticks % 240) == 0) {
			U_LOG_W("#868 gl repaint: ticks=%llu count=%llu armed=%d in_frame=%d",
			        (unsigned long long)c->repaint.ticks, (unsigned long long)c->repaint.count,
			        (int)c->repaint.armed, (int)c->repaint.app_frame_in_progress);
		}

		if (!c->repaint.armed || c->repaint.app_frame_in_progress) {
			continue;
		}
		// #1257: interval-aware gate — one missed vblank when the measured
		// app cadence is stable and slow, the legacy 2-period constant
		// otherwise. See u_repaint_gate.h.
		if (c->repaint.force != 1 &&
		    !u_repaint_gate_open(&c->repaint.gate, os_monotonic_get_ns(), period_ns, &c->repaint.partition)) {
			continue;
		}

#ifdef XRT_GL_HUB
		/*
		 * #2317 P3: under the hub the replay is the hub's re-weave of the frame
		 * it last wove — no GL work and no GL context. The hub paces (its
		 * target's scanout wait + #884 late sleep, skipped under an engaged
		 * #1257 partition), admits (#1339) and fires, exactly as for the D3D11
		 * shim (#2342 P2c). The hold is taken under the lock so a retire cannot
		 * free what the unlocked wait reads.
		 */
		if (c->hub.active) {
			if (c->repaint.partition.next_release_ns == 0) {
				void *hold = NULL;
				os_mutex_lock(&c->mutex);
				if (c->hub.active) {
					hold = comp_hub_d3d11_repaint_pace_hold(c->hub.split);
				}
				os_mutex_unlock(&c->mutex);
				comp_hub_d3d11_repaint_pace_wait(hold);
			}
			os_mutex_lock(&c->mutex);
			if (!os_thread_helper_is_running(&c->repaint_thread) || !c->hub.active || !c->repaint.armed ||
			    c->repaint.app_frame_in_progress || !comp_hub_d3d11_has_weave_slot(c->hub.split) ||
			    (c->repaint.force != 1 && !u_repaint_gate_open(&c->repaint.gate, os_monotonic_get_ns(),
			                                                   period_ns, &c->repaint.partition))) {
				os_mutex_unlock(&c->mutex);
				continue;
			}
			const uint64_t hub_rp_start_ns = os_monotonic_get_ns();
			const struct xrt_rect cv = {};
			const enum comp_hub_d3d11_repaint_result rr =
			    comp_hub_d3d11_repaint(c->hub.split, c->repaint.partition.next_release_ns != 0, &cv);
			if (rr == COMP_HUB_D3D11_REPAINT_NOT_ADMITTED || rr == COMP_HUB_D3D11_REPAINT_NO_FRAME) {
				os_mutex_unlock(&c->mutex);
				continue;
			}
			c->repaint.count++;
			u_repaint_gate_note_repaint(&c->repaint.gate, hub_rp_start_ns);
			os_mutex_unlock(&c->mutex);
			static bool hub_logged = false;
			if (!hub_logged) {
				hub_logged = true;
				U_LOG_W(
				    "#868: repainting via the D3D11 hub at %.1f Hz while the app is between frames "
				    "(#2317 P3)",
				    hz);
			}
			continue;
		}
#endif

		os_mutex_lock(&c->mutex);

		if (!os_thread_helper_is_running(&c->repaint_thread) || !c->repaint.armed ||
		    c->repaint.app_frame_in_progress || c->display_processor == NULL ||
		    c->repaint.atlas_tex == 0) {
			os_mutex_unlock(&c->mutex);
			continue;
		}
		// Re-run the gate under the lock (was a bare `quiet < period` floor;
		// the #1257 adaptive window opens at half a period).
		if (c->repaint.force != 1 &&
		    !u_repaint_gate_open(&c->repaint.gate, os_monotonic_get_ns(), period_ns, &c->repaint.partition)) {
			os_mutex_unlock(&c->mutex);
			continue;
		}

		// #1339: spacing is stamped from the START of the fire, so each
		// platform arm below stamps this immediately before its present. Not
		// const, and declared out here, because the two arms are separate
		// preprocessor branches that converge on one note_repaint call.
		// Stamped again inside each platform arm; initialised (not 0) so a
		// future arm that forgets cannot disable the spacing floor entirely
		// (note_repaint(0) reads back as "no previous repaint").
		uint64_t rp_start_ns = os_monotonic_get_ns();

#ifdef XRT_OS_WINDOWS
		if (c->hdc == NULL || c->hglrc == NULL) {
			os_mutex_unlock(&c->mutex);
			continue;
		}
		// Claim the context. Nothing else holds it: the frame path released it
		// before returning, and the lock keeps it that way for this replay.
		if (!wglMakeCurrent(c->hdc, c->hglrc)) {
			os_mutex_unlock(&c->mutex);
			continue;
		}

		/*
		 * #868 diag: what GL state does the replay INHERIT?
		 *
		 * layer_commit saves and resets DEPTH_TEST / BLEND / CULL_FACE /
		 * SCISSOR_TEST before rendering, because GL state is per-context and
		 * sticky. The repaint path never did that — it was extracted from the
		 * present half only. If any of these read as enabled here, the replay
		 * is compositing under different state than the app frame, which would
		 * explain a black 2D band that survives re-flattening (the flatten is
		 * fine; the composite that consumes it is not).
		 *
		 * Measured before changing anything: the last GL "fix" applied without
		 * this step made things worse and had to be reverted.
		 */
		{
			static int logged = 0;
			if (logged < 5) {
				logged++;
				U_LOG_W("#868 gl repaint inherits: depth=%d blend=%d cull=%d scissor=%d fbo=%d",
				        (int)glIsEnabled(GL_DEPTH_TEST), (int)glIsEnabled(GL_BLEND),
				        (int)glIsEnabled(GL_CULL_FACE), (int)glIsEnabled(GL_SCISSOR_TEST),
				        [] { GLint fb = 0; glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb); return (int)fb; }());
			}
		}

		rp_start_ns = os_monotonic_get_ns();
		gl_window_present(c, c->repaint.atlas_tex, c->repaint.last_dt, /*is_repaint=*/true);

		// Release unconditionally — see the note above about wedging the app.
		wglMakeCurrent(NULL, NULL);
#elif defined(__APPLE__)
		// Only ever a compositor-PRIVATE context here: an app-owned one keeps
		// this thread from starting at all (#1947, see the create path). The
		// CGL lock is the one AppKit takes around -[NSOpenGLContext update]
		// when the view's surface changes on the main thread.
		comp_gl_window_macos_lock(c->macos_window);
		comp_gl_window_macos_make_current(c->macos_window);
		rp_start_ns = os_monotonic_get_ns();
		gl_window_present(c, c->repaint.atlas_tex, c->repaint.last_dt, /*is_repaint=*/true);
		comp_gl_window_macos_unlock(c->macos_window);
#endif

		c->repaint.count++;
		u_repaint_gate_note_repaint(&c->repaint.gate, rp_start_ns);
		os_mutex_unlock(&c->mutex);

		static bool logged = false;
		if (!logged) {
			logged = true;
			U_LOG_W("#868: repainting last atlas at %.1f Hz while the app is between frames "
			        "(set DXR_WEAVE_REPAINT=0 to disable)",
			        hz);
		}
	}

	return NULL;
}

/*!
 * Render one `XrCompositionLayerQuad` into every view tile it is visible in
 * (#1581). Ported from the D3D11 reference `render_quad_layer()` and the D3D12
 * port of it, and sharing every policy decision with them through
 * comp_layer_view_camera.h rather than restating any of it here.
 *
 * Views are the INNER loop, so the source texture is bound and its sRGB-decode
 * parameter set ONCE per layer rather than once per tile; only the MVP, the
 * blend mode and the viewport differ per view.
 *
 * @param view_count This frame's active view count — the same one the
 *                   projection blit tiled by.
 * @param cameras    This frame's per-view cameras (#1580), the SAME ones the
 *                   projection tiles were framed by. A quad composed through
 *                   any other camera lands on different display pixels than
 *                   projection content at the same world pose.
 * @param tiles      Per-view painter's-order state (#1598). A quad MARKS the
 *                   tile it painted so a projection layer submitted after it
 *                   blends over it, but it can never take the base slot.
 */
static void
gl_render_quad_layer(struct comp_gl_compositor *c,
                     const struct comp_layer *layer,
                     uint32_t view_count,
                     const struct comp_layer_view_camera *cameras,
                     struct comp_layer_tile_state *tiles)
{
	const struct xrt_layer_data *data = &layer->data;
	const struct xrt_layer_quad_data *q = &data->quad;

	/*
	 * Which tiles does this quad reach at all?
	 *
	 * Per-eye visibility is view-count aware (#1580): the local
	 * `view_index == 0 / == 1` rule every backend started from silently
	 * dropped an eye-specific quad in every view past the second, which a
	 * 2x2 quad mode has.
	 *
	 * #1590's facing test is a PREDICATE, not rasterizer culling — this
	 * pipeline, like every other in the tree, never enables GL_CULL_FACE.
	 * The spec is normative ("the back face is not visible and must not be
	 * drawn by the runtime") and the camera is THIS view's, so a quad turned
	 * away in one eye and toward the other is dropped per eye. Its absence
	 * is what left the CTS QuadOcclusion case showing a full-view red
	 * back-face on this backend.
	 *
	 * Resolved up front so a quad no view can see costs no bind at all.
	 */
	bool visible[XRT_MAX_VIEWS] = {};
	bool any_visible = false;
	for (uint32_t vi = 0; vi < view_count && vi < XRT_MAX_VIEWS; vi++) {
		visible[vi] = is_layer_view_visible_n(data, vi, view_count) &&
		              comp_layer_quad_is_front_facing(&q->pose, &cameras[vi].pose.position);
		any_visible = any_visible || visible[vi];
	}
	if (!any_visible) {
		return;
	}

	struct xrt_swapchain *qsc = layer->sc_array[0];
	if (qsc == NULL) {
		return;
	}
	struct comp_gl_swapchain *qgsc = gl_swapchain(qsc);
	const uint32_t img_idx = q->sub.image_index;
	if (img_idx >= qgsc->image_count) {
		return;
	}

	// #1610: GL_FRAMEBUFFER_SRGB belongs to the PASS, not to this draw — it
	// is on for the whole atlas pass when that pass is painting the private
	// GL_SRGB8_ALPHA8 compose target and off when it is painting the atlas
	// directly, and a quad that toggled it here would blend in a different
	// space from the projection tile it sits on. This used to disable it
	// unconditionally, which was right only while the atlas was the sole
	// target. The matching sample-side decision is the bind below.
	glDisable(GL_DEPTH_TEST);

	struct xrt_normalized_rect nr = q->sub.norm_rect;
	if (nr.w == 0.0f || nr.h == 0.0f) {
		nr.x = 0.0f;
		nr.y = 0.0f;
		nr.w = 1.0f;
		nr.h = 1.0f;
	}
	float pt[4] = {nr.x, nr.y, nr.w, nr.h};
	if (data->flip_y) {
		pt[1] += pt[3];
		pt[3] = -pt[3];
	}

	// #1601: honour subImage.imageArrayIndex. Gated on the SWAPCHAIN's
	// target, not on array_index != 0 — it is the SAMPLER's dimension that
	// has to match, so even slice 0 of an arraySize>1 swapchain belongs on
	// the sampler2DArray variant.
	const bool layered = qgsc->target == GL_TEXTURE_2D_ARRAY;
	const GLuint prog = layered ? c->program_quad_array : c->program_quad;
	glUseProgram(prog);
	const GLint loc_mvp = glGetUniformLocation(prog, "u_mvp");
	const GLint loc_pt = glGetUniformLocation(prog, "u_post_transform");
	const GLint loc_cscale = glGetUniformLocation(prog, "u_color_scale");
	const GLint loc_cbias = glGetUniformLocation(prog, "u_color_bias");
	glUniform4fv(loc_pt, 1, pt);

	glActiveTexture(GL_TEXTURE0);
	// #1589: the same reading of this frame's target the projection blit and
	// the window-space pass take — decode when the target encodes on write,
	// pass the bytes through when it does not.
	gl_bind_layer_source(qgsc->target, qgsc->textures[img_idx], c->compose_active);
	glUniform1i(glGetUniformLocation(prog, "u_texture"), 0);
	if (layered) {
		glUniform1f(glGetUniformLocation(prog, "u_layer"), (float)q->sub.array_index);
	}

	// Same effective grid (#542) the projection and window-space passes tile
	// by, read the same way — a 1-vs-columns disagreement is exactly the
	// stride bug #1666 was on the service.
	const uint32_t cols = c->eff_cols > 0 ? c->eff_cols : c->tile_columns;
	const uint32_t rows = c->eff_rows > 0 ? c->eff_rows : c->tile_rows;
	const uint32_t tile_w = c->eff_tile_w > 0 ? c->eff_tile_w : c->view_width;
	const uint32_t tile_h = c->eff_tile_h > 0 ? c->eff_tile_h : c->view_height;

	// The scissor is mandatory, not belt-and-braces: unlike the
	// fullscreen-triangle passes around it, a projected quad's geometry can
	// extend past the viewport rect and GL viewports do not clip. The spill
	// would land in the NEIGHBOUR view's tile and the DP would weave it as
	// ghosting in the wrong eye.
	glEnable(GL_SCISSOR_TEST);

	for (uint32_t vi = 0; vi < view_count && vi < XRT_MAX_VIEWS; vi++) {
		if (!visible[vi]) {
			continue;
		}

		// Model * view * projection through THIS view's camera, exactly
		// as the D3D11 reference's render_quad_layer: model = pose *
		// scale(size.x, size.y, 1), view from the camera pose, Y-up
		// infinite-reverse projection from the camera fov at near = 0.1.
		struct xrt_matrix_4x4 model, view_mat, proj_mat, mv, mvp;
		const struct xrt_vec3 qscale = {q->size.x, q->size.y, 1.0f};
		math_matrix_4x4_model(&q->pose, &qscale, &model);
		math_matrix_4x4_view_from_pose(&cameras[vi].pose, &view_mat);
		math_matrix_4x4_projection_d3d_infinite_reverse(&cameras[vi].fov, 0.1f, &proj_mat);
		math_matrix_4x4_multiply(&view_mat, &model, &mv);
		math_matrix_4x4_multiply(&proj_mat, &mv, &mvp);

		float cscale[4] = {1.0f, 1.0f, 1.0f, 1.0f};
		float cbias[4] = {0.0f, 0.0f, 0.0f, 0.0f};
		if (data->flags & XRT_LAYER_COMPOSITION_COLOR_BIAS_SCALE) {
			cscale[0] = data->color_scale.r;
			cscale[1] = data->color_scale.g;
			cscale[2] = data->color_scale.b;
			cscale[3] = data->color_scale.a;
			cbias[0] = data->color_bias.r;
			cbias[1] = data->color_bias.g;
			cbias[2] = data->color_bias.b;
			cbias[3] = data->color_bias.a;
		}

		/*
		 * #1599/#1621: the SHARED three-way rule. A quad covers part of a
		 * tile, so it is never the tile's base cover and can never reach
		 * REPLACE — the first-in-tile gate belongs to the full-tile
		 * projection blit alone. It does MARK the tile, so a projection
		 * layer submitted after it blends over it rather than erasing it,
		 * which is the whole point of composing the two in one loop.
		 *
		 * Resolved BEFORE the uniforms go down because an unflagged quad
		 * is an OPAQUE_COVER, whose alpha-of-one is emitted by the SHADER
		 * (no fixed-function blend factor can synthesise a constant one) —
		 * the fold is half of that mode, the blend state is the other.
		 */
		const enum comp_layer_blend_mode mode = comp_layer_subrect_blend_mode(&tiles[vi], data->flags);
		comp_layer_blend_fold_opaque_cover(mode, cscale, cbias);
		gl_apply_blend_mode(mode);

		glUniformMatrix4fv(loc_mvp, 1, GL_FALSE, mvp.v);
		glUniform4fv(loc_cscale, 1, cscale);
		glUniform4fv(loc_cbias, 1, cbias);

		// #1625: the row index is flipped for GL's bottom-left framebuffer
		// origin, exactly as in the projection pass — a quad must land in
		// the same physical tile its view's projection content did.
		uint32_t tox = 0, toy = 0;
		u_tiling_view_origin_gl(vi, cols, rows, tile_w, tile_h, &tox, &toy);
		gl_atlas_viewport(c, (GLint)tox, (GLint)toy, (GLsizei)tile_w, (GLsizei)tile_h);
		gl_atlas_scissor(c, (GLint)tox, (GLint)toy, (GLsizei)tile_w, (GLsizei)tile_h);

		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

		// One line per process, at the first quad GL ever draws — the
		// hardware leg's discriminator between "the port is live" and "the
		// frame carried no quad". NEVER per frame.
		static bool first_quad_logged = false;
		if (!first_quad_logged) {
			first_quad_logged = true;
			U_LOG_W("#1581: GL drew its first quad layer");
		}
	}

	// Hand the pass back the way the projection blit expects it: no scissor
	// (the blits around this one set a viewport but never a scissor, and a
	// stale per-tile one would clip them). Blending is re-stated per draw by
	// every caller in the loop, so it is left as the last mode set it.
	glDisable(GL_SCISSOR_TEST);
}

/*!
 * Render one `XR_KHR_composition_layer_equirect2` layer into every view tile it
 * is visible in (#1602). Ported from the D3D11 reference render_equirect2_layer()
 * and the D3D12 port of it, off a GLSL twin of the same shader (VS_EQUIRECT2 /
 * FS_EQUIRECT2_* above) and sharing every policy decision with them through
 * comp_layer_view_camera.h rather than restating any of it here.
 *
 * Mechanically unlike every other draw in this file: there is no model geometry
 * and no MVP. The vertex shader emits a fullscreen strip carrying a per-pixel
 * CAMERA RAY, and the fragment shader intersects that ray with the layer's
 * sphere and reads spherical UVs off the hit. So what goes down is the INVERSE
 * model-view (rays are cast in the layer's model space) plus the frustum's
 * tangent extents, not a forward transform — which is also why this draw needs
 * no Y-up-vs-Y-down decision the way the quad MVP did (#1580): no projection
 * matrix is ever built.
 *
 * The strip is fullscreen in NDC, so the per-view VIEWPORT is what confines it
 * to the tile, and the SCISSOR is what keeps it there (GL viewports do not
 * clip) — the same pair gl_render_quad_layer relies on.
 *
 * Structured like gl_render_quad_layer: views are the INNER loop, so the source
 * is bound and its sRGB-decode parameter set ONCE per layer rather than once
 * per tile; only the constants, the blend mode and the viewport differ per view.
 *
 * @param view_count This frame's active view count — the same one the projection
 *                   blit tiled by.
 * @param cameras    This frame's per-view cameras (#1580), the SAME ones the
 *                   projection tiles were framed by, so an equirect2 background
 *                   and a quad at the same world pose land on consistent
 *                   display pixels.
 * @param tiles      Per-view painter's-order state (#1598). An equirect2 layer
 *                   paints only the sphere section it covers, so it MARKS the
 *                   tile (a projection layer submitted after it blends over it
 *                   rather than erasing it) but can never take the base slot.
 */
static void
gl_render_equirect2_layer(struct comp_gl_compositor *c,
                          const struct comp_layer *layer,
                          uint32_t view_count,
                          const struct comp_layer_view_camera *cameras,
                          struct comp_layer_tile_state *tiles)
{
	const struct xrt_layer_data *data = &layer->data;
	const struct xrt_layer_equirect2_data *eq = &data->equirect2;

	/*
	 * Per-eye visibility, view-count aware (#1580). NO front-facing test: a
	 * sphere has no back face to cull. #1590's rule is normative for QUADS
	 * specifically ("only front face of the quad surface is visible"), and
	 * applying it here would drop a viewer standing INSIDE the sphere, which
	 * is the ordinary case for a 360 background and is literally CTS
	 * Equirect2 subtests 1-4.
	 */
	bool visible[XRT_MAX_VIEWS] = {};
	bool any_visible = false;
	for (uint32_t vi = 0; vi < view_count && vi < XRT_MAX_VIEWS; vi++) {
		visible[vi] = is_layer_view_visible_n(data, vi, view_count);
		any_visible = any_visible || visible[vi];
	}
	if (!any_visible) {
		return;
	}

	struct xrt_swapchain *xsc = layer->sc_array[0];
	if (xsc == NULL) {
		return;
	}
	struct comp_gl_swapchain *gsc = gl_swapchain(xsc);
	const uint32_t img_idx = eq->sub.image_index;
	if (img_idx >= gsc->image_count) {
		return;
	}

	// #1610: GL_FRAMEBUFFER_SRGB belongs to the PASS, not to this draw — see
	// the same note in gl_render_quad_layer. Toggling it here would blend this
	// layer in a different space from the projection tile it sits on.
	glDisable(GL_DEPTH_TEST);

	// #1601: honour subImage.imageArrayIndex. Gated on the SWAPCHAIN's target,
	// not on array_index != 0 — it is the SAMPLER's dimension that has to
	// match, so even slice 0 of an arraySize>1 swapchain belongs on the
	// sampler2DArray variant.
	const bool layered = gsc->target == GL_TEXTURE_2D_ARRAY;
	const GLuint prog = layered ? c->program_equirect2_array : c->program_equirect2;
	glUseProgram(prog);

	const GLint loc_mv_inv = glGetUniformLocation(prog, "u_mv_inverse");
	const GLint loc_to_tangent = glGetUniformLocation(prog, "u_to_tangent");
	const GLint loc_pt = glGetUniformLocation(prog, "u_post_transform");
	const GLint loc_cscale = glGetUniformLocation(prog, "u_color_scale");
	const GLint loc_cbias = glGetUniformLocation(prog, "u_color_bias");

	/*
	 * The three sphere constants and the sub-rect are per LAYER, not per view
	 * — only the camera-derived ones below change per tile.
	 *
	 * The spec says +INFINITY for "as far away as possible"; the shader spells
	 * that zero and skips the intersection entirely, using the ray direction.
	 */
	glUniform1f(glGetUniformLocation(prog, "u_radius"), std::isinf(eq->radius) ? 0.0f : eq->radius);
	glUniform1f(glGetUniformLocation(prog, "u_central_horizontal_angle"), eq->central_horizontal_angle);
	glUniform1f(glGetUniformLocation(prog, "u_upper_vertical_angle"), eq->upper_vertical_angle);
	glUniform1f(glGetUniformLocation(prog, "u_lower_vertical_angle"), eq->lower_vertical_angle);

	// Sub-rect, read exactly as the quad draw and the projection blit read
	// theirs. The GL texture-origin flip is the SHADER's (see VS_EQUIRECT2's
	// block comment) so these keep Equirect2LayerConstants' semantics.
	struct xrt_normalized_rect nr = eq->sub.norm_rect;
	if (nr.w == 0.0f || nr.h == 0.0f) {
		nr.x = 0.0f;
		nr.y = 0.0f;
		nr.w = 1.0f;
		nr.h = 1.0f;
	}
	float pt[4] = {nr.x, nr.y, nr.w, nr.h};
	if (data->flip_y) {
		pt[1] += pt[3];
		pt[3] = -pt[3];
	}
	glUniform4fv(loc_pt, 1, pt);

	glActiveTexture(GL_TEXTURE0);
	// #1589: the same reading of this frame's target every other layer source
	// in this pass takes — decode when the target encodes on write, pass the
	// bytes through when it does not. An equirect2 frame never actually takes
	// the fast path (gl_frame_takes_fast_path counts this layer as a
	// contributor), but the bind asks rather than assuming.
	gl_bind_layer_source(gsc->target, gsc->textures[img_idx], c->compose_active);
	glUniform1i(glGetUniformLocation(prog, "u_texture"), 0);
	if (layered) {
		glUniform1f(glGetUniformLocation(prog, "u_layer"), (float)eq->sub.array_index);
	}

	// Same effective grid (#542) the projection, quad and window-space passes
	// tile by, read the same way.
	const uint32_t cols = c->eff_cols > 0 ? c->eff_cols : c->tile_columns;
	const uint32_t rows = c->eff_rows > 0 ? c->eff_rows : c->tile_rows;
	const uint32_t tile_w = c->eff_tile_w > 0 ? c->eff_tile_w : c->view_width;
	const uint32_t tile_h = c->eff_tile_h > 0 ? c->eff_tile_h : c->view_height;

	// Mandatory, not belt-and-braces: the strip is FULLSCREEN in NDC, so
	// without the scissor every tile's draw would paint the whole atlas and
	// the last view would win. (For the quad it is the projected geometry that
	// can spill; here it always does.)
	glEnable(GL_SCISSOR_TEST);

	for (uint32_t vi = 0; vi < view_count && vi < XRT_MAX_VIEWS; vi++) {
		if (!visible[vi]) {
			continue;
		}

		// Inverse model-view: the shader casts rays FROM the camera INTO
		// the layer's model space, so it needs the inverse of the forward
		// transform. No projection matrix is built — see the note above.
		struct xrt_matrix_4x4 model, view_mat, mv, mv_inv;
		const struct xrt_vec3 scale = {1.0f, 1.0f, 1.0f};
		math_matrix_4x4_model(&eq->pose, &scale, &model);
		math_matrix_4x4_view_from_pose(&cameras[vi].pose, &view_mat);
		math_matrix_4x4_multiply(&view_mat, &model, &mv);
		math_matrix_4x4_inverse(&mv, &mv_inv);
		glUniformMatrix4fv(loc_mv_inv, 1, GL_FALSE, mv_inv.v);

		// The frustum's tangent extents at the unit plane, which is how the
		// vertex shader turns a [0,1] screen position into a ray. THE ONLY
		// place this view's FOV enters.
		const struct xrt_fov *fov = &cameras[vi].fov;
		float to_tangent[4];
		to_tangent[0] = tanf(fov->angle_left);
		to_tangent[1] = tanf(fov->angle_down);
		to_tangent[2] = tanf(fov->angle_right) - tanf(fov->angle_left);
		to_tangent[3] = tanf(fov->angle_up) - tanf(fov->angle_down);
		glUniform4fv(loc_to_tangent, 1, to_tangent);

		float cscale[4] = {1.0f, 1.0f, 1.0f, 1.0f};
		float cbias[4] = {0.0f, 0.0f, 0.0f, 0.0f};
		if (data->flags & XRT_LAYER_COMPOSITION_COLOR_BIAS_SCALE) {
			cscale[0] = data->color_scale.r;
			cscale[1] = data->color_scale.g;
			cscale[2] = data->color_scale.b;
			cscale[3] = data->color_scale.a;
			cbias[0] = data->color_bias.r;
			cbias[1] = data->color_bias.g;
			cbias[2] = data->color_bias.b;
			cbias[3] = data->color_bias.a;
		}

		/*
		 * #1599: the SHARED three-way rule, through the SUB-RECT spelling.
		 * An equirect2 layer paints only the sphere section it covers, so
		 * it cannot establish the tile's alpha and must never take the base
		 * slot — cleared atlas or not. It still MARKS the tile.
		 *
		 * An unflagged layer is an OPAQUE_COVER whose alpha-of-one the
		 * SHADER emits, folded into the scale/bias channel here. Fragments
		 * outside the layer's angular extent never reach that line — they
		 * `discard` — so the fold raises alpha exactly where the layer
		 * covers and nowhere else, which is what "the layer's alpha is one"
		 * means.
		 */
		const enum comp_layer_blend_mode mode = comp_layer_subrect_blend_mode(&tiles[vi], data->flags);
		comp_layer_blend_fold_opaque_cover(mode, cscale, cbias);
		gl_apply_blend_mode(mode);

		glUniform4fv(loc_cscale, 1, cscale);
		glUniform4fv(loc_cbias, 1, cbias);

		// #1625: the row index is flipped for GL's bottom-left framebuffer
		// origin, exactly as in the projection and quad passes — this layer
		// must land in the same physical tile its view's projection content
		// did.
		uint32_t tox = 0, toy = 0;
		u_tiling_view_origin_gl(vi, cols, rows, tile_w, tile_h, &tox, &toy);
		gl_atlas_viewport(c, (GLint)tox, (GLint)toy, (GLsizei)tile_w, (GLsizei)tile_h);
		gl_atlas_scissor(c, (GLint)tox, (GLint)toy, (GLsizei)tile_w, (GLsizei)tile_h);

		// Fullscreen strip, 4 vertices — the viewport/scissor restrict it.
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

		// One line per process, at the first equirect2 GL ever draws — the
		// hardware leg's discriminator between "the port is live" and "the
		// frame carried no equirect2". NEVER per frame.
		static bool first_equirect2_logged = false;
		if (!first_equirect2_logged) {
			first_equirect2_logged = true;
			U_LOG_W("#1602: GL drew its first equirect2 layer");
		}
	}

	// Hand the pass back the way the projection blit expects it — same
	// contract as gl_render_quad_layer's tail.
	glDisable(GL_SCISSOR_TEST);
}

/*!
 * #1589/#1610 — does this frame take the raw (pre-#1589) path?
 *
 * Counts the layers this backend will actually PAINT into the atlas (a type it
 * only warns about does not count) and asks whether every source is already
 * encoded, then defers to the SHARED predicate so all five backends answer
 * alike. The answer is a different TARGET and a different SOURCE BIND for the
 * same draws — every layer is still drawn either way — which is what makes the
 * shared predicate directly usable here (see its @warning: a backend whose fast
 * path is a different MECHANISM would have to AND in a structural term).
 *
 * GL does AND in one term, and it is a CAPABILITY rather than a colour rule:
 * the fast path's whole premise is reading an sRGB source WITHOUT decoding,
 * which only GL_EXT_texture_sRGB_decode can express. On a stack without it the
 * hardware decodes whether we ask or not, so a "fast" frame would write linear
 * values into the ENCODED atlas and come out ~a stop too dark — the compose
 * target, which decodes on sample and encodes on write, is the CORRECT answer
 * there. The hatch is checked first so it stays one switch: under
 * DXR_COLOR_LEGACY_UNORM_ENCODED nothing ever composes, whatever the stack can
 * or cannot express.
 */
static bool
gl_frame_takes_fast_path(struct comp_gl_compositor *c)
{
	uint32_t contributing = 0;
	bool base_is_projection = false;
	bool all_sources_srgb = true;

	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		struct comp_layer *layer = &c->layer_accum.layers[i];
		uint32_t sc_count = 0;

		switch (layer->data.type) {
		case XRT_LAYER_PROJECTION:
		case XRT_LAYER_PROJECTION_DEPTH:
			if (contributing == 0) {
				base_is_projection = true;
			}
			contributing++;
			sc_count = layer->data.view_count;
			break;
		case XRT_LAYER_ZONE_3D:
			contributing++;
			sc_count = layer->data.view_count;
			break;
		case XRT_LAYER_QUAD:
		case XRT_LAYER_WINDOW_SPACE:
		// #1602: equirect2 IS drawn on this backend now
		// (gl_render_equirect2_layer), so it contributes exactly like a
		// quad does — it covers a sphere SECTION of the tile and blends
		// over what is under it. Leaving it in `default:` would let a
		// lone equirect2 frame take the fast path and blend in encoded
		// space.
		case XRT_LAYER_EQUIRECT2:
			// All three cover a SUB-RECT of the tile and blend over
			// whatever is under them, so any one alone is already a
			// compose case.
			contributing++;
			sc_count = 1;
			break;
		default:
			// Local2D is composited POST-weave, not into the atlas, so
			// it is not this decision's business (it owns its own
			// linear-blend target, #1795 — see
			// gl_ensure_local2d_linear_target).
			// Cylinder / equirect1 / cube are accepted by the
			// compositor, warned about, and never drawn on this backend
			// (#1544). A type that starts drawing into the atlas here
			// must move up.
			break;
		}

		if (sc_count > XRT_MAX_VIEWS) {
			sc_count = XRT_MAX_VIEWS;
		}
		for (uint32_t v = 0; v < sc_count; v++) {
			if (layer->sc_array[v] == NULL) {
				continue;
			}
			if (!gl_swapchain_is_srgb(gl_swapchain(layer->sc_array[v]))) {
				all_sources_srgb = false;
			}
		}
	}

	// XR_DXR_cursor_depth v5: the runtime-drawn cursor is one more sub-rect
	// layer blended over the frame, so it is a compose case like a quad -
	// and a scene-linear (UNORM) sprite owes the encode.
	if (c->cursor_draw.pending) {
		contributing++;
		if (!c->cursor_draw.pending_source_srgb) {
			all_sources_srgb = false;
		}
	}

	if (c->legacy_color) {
		return true;
	}
	return u_color_compose_fast_path(c->legacy_color, contributing, base_is_projection, all_sources_srgb) &&
	       gl_has_srgb_decode_ext();
}

/*
 *
 * XR_DXR_cursor_depth v5 - the runtime draws the cursor (ADR-046 Amendment 2 B)
 *
 * After the app's layers are composited into the atlas (projection, quad,
 * window-space) and before the display processor, one sprite per view: a
 * textured, alpha-blended triangle strip, depth test off, scissored to the
 * tile, at the corners the state tracker's per-view map gives. It draws into
 * whatever the atlas pass is painting - the private GL_SRGB8_ALPHA8 compose
 * target with GL_FRAMEBUFFER_SRGB on (linear blend, sources decoded), or the
 * ENCODED atlas directly on the fast path (sources read undecoded) - and
 * binds its source through gl_bind_layer_source(), the same rule as every
 * layer, so the atlas is never double-encoded. Built on the first request.
 *
 */

static const char *VS_CURSOR =
    "#version 330 core\n"
    "// corners[k]: xy = NDC, zw = texture uv; a 4-vertex triangle strip.\n"
    "uniform vec4 u_corners[4];\n"
    "out vec2 v_uv;\n"
    "void main() {\n"
    "    vec4 c = u_corners[gl_VertexID];\n"
    "    v_uv = c.zw;\n"
    "    gl_Position = vec4(c.xy, 0.0, 1.0);\n"
    "}\n";

static const char *FS_CURSOR =
    "#version 330 core\n"
    "in vec2 v_uv;\n"
    "out vec4 fragColor;\n"
    "uniform sampler2D u_texture;\n"
    "void main() {\n"
    "    fragColor = texture(u_texture, v_uv);\n"
    "}\n";

// ADR-046 Amendment 2 B.7: the lifted cursor, softened against crosstalk -
// the same kernel as the Metal / D3D11 / Vulkan variants. u_soften.xy = blur
// radius in sprite uv, .z = opacity, .w = 1 for a STRAIGHT-alpha sprite (the
// app's), 0 for the premultiplied default look. The quad is padded by the
// radius; a tap outside 0..1 is transparent. 13 taps: centre, 4 at r/2, 8 at
// r (Gaussian, sigma 0.6 r), accumulated premultiplied so a straight sprite's
// clear texels add no colour.
static const char *FS_CURSOR_SOFT =
    "#version 330 core\n"
    "in vec2 v_uv;\n"
    "out vec4 fragColor;\n"
    "uniform sampler2D u_texture;\n"
    "uniform vec4 u_soften;\n"
    "vec4 soft_tap(vec2 uv, bool straight) {\n"
    "    vec4 s = texture(u_texture, uv);\n"
    "    if (straight) { s.rgb *= s.a; }\n"
    "    bool inside = uv.x >= 0.0 && uv.y >= 0.0 && uv.x <= 1.0 && uv.y <= 1.0;\n"
    "    return inside ? s : vec4(0.0);\n"
    "}\n"
    "void main() {\n"
    "    bool straight = u_soften.w > 0.5;\n"
    "    vec2 r = u_soften.xy;\n"
    "    vec4 acc = soft_tap(v_uv, straight);\n"
    "    float wsum = 1.0;\n"
    "    if (r.x > 0.0 || r.y > 0.0) {\n"
    "        const float wi = 0.7066;\n"
    "        const float wo = 0.2494;\n"
    "        acc += wi * soft_tap(v_uv + vec2(0.5, 0.0) * r, straight);\n"
    "        acc += wi * soft_tap(v_uv + vec2(-0.5, 0.0) * r, straight);\n"
    "        acc += wi * soft_tap(v_uv + vec2(0.0, 0.5) * r, straight);\n"
    "        acc += wi * soft_tap(v_uv + vec2(0.0, -0.5) * r, straight);\n"
    "        for (int k = 0; k < 8; k++) {\n"
    "            float a = 0.3927 + 0.7854 * float(k);\n"
    "            acc += wo * soft_tap(v_uv + vec2(cos(a), sin(a)) * r, straight);\n"
    "        }\n"
    "        wsum += 4.0 * wi + 8.0 * wo;\n"
    "    }\n"
    "    acc /= wsum;\n"
    "    if (straight) {\n"
    "        vec3 rgb = acc.a > 1e-5 ? acc.rgb / acc.a : vec3(0.0);\n"
    "        fragColor = vec4(rgb, acc.a * u_soften.z);\n"
    "    } else {\n"
    "        fragColor = acc * u_soften.z;\n"
    "    }\n"
    "}\n";

/*!
 * The softening program, built on the first frame that softens. A failure is
 * logged once and the cursor is drawn crisp - softening never refuses it.
 */
static bool
gl_cursor_ensure_soft_program(struct comp_gl_compositor *c)
{
	if (c->cursor_draw.program_soft != 0) {
		return true;
	}
	if (c->cursor_draw.program_soft_failed) {
		return false;
	}
	c->cursor_draw.program_soft = create_program(VS_CURSOR, FS_CURSOR_SOFT);
	if (c->cursor_draw.program_soft == 0) {
		c->cursor_draw.program_soft_failed = true; // never retried per frame
		U_LOG_E("cursor_draw: GL softening program build failed - the cursor is drawn crisp (ADR-046 B.7)");
		return false;
	}
	c->cursor_draw.loc_soft_corners = glGetUniformLocation(c->cursor_draw.program_soft, "u_corners");
	c->cursor_draw.loc_soft_tex = glGetUniformLocation(c->cursor_draw.program_soft, "u_texture");
	c->cursor_draw.loc_soft_params = glGetUniformLocation(c->cursor_draw.program_soft, "u_soften");
	return true;
}

static bool
gl_cursor_ensure_program(struct comp_gl_compositor *c)
{
	if (c->cursor_draw.program != 0) {
		return true;
	}
	if (c->cursor_draw.program_failed) {
		return false;
	}
	c->cursor_draw.program = create_program(VS_CURSOR, FS_CURSOR);
	if (c->cursor_draw.program == 0) {
		c->cursor_draw.program_failed = true; // never retried per frame
		U_LOG_E("cursor_draw: GL program build failed - cursor not drawn");
		return false;
	}
	c->cursor_draw.loc_corners = glGetUniformLocation(c->cursor_draw.program, "u_corners");
	c->cursor_draw.loc_tex = glGetUniformLocation(c->cursor_draw.program, "u_texture");
	return true;
}

/*!
 * The default look (Amendment 2 A.6), shared with the Metal and Vulkan
 * compositors (comp_cursor_look). Uploaded only when its image changes, as
 * GL_SRGB8_ALPHA8 so gl_bind_layer_source() can read it decoded (compose
 * target) or undecoded (fast path); GL_RGBA8 holding the same encoded bytes
 * on a stack without GL_EXT_texture_sRGB_decode, where only the latter is
 * expressible. Rows go in top row first, so texture t = 0 is the TOP.
 */
static bool
gl_cursor_update_default(struct comp_gl_compositor *c, float backing_scale)
{
	struct comp_cursor_look *look = &c->cursor_draw.look;
	if (!comp_cursor_look_update(look, backing_scale)) {
		return c->cursor_draw.default_tex != 0;
	}
	if (c->cursor_draw.default_uploaded && c->cursor_draw.default_gen == look->generation) {
		return true;
	}
	if (c->cursor_draw.default_tex == 0) {
		glGenTextures(1, &c->cursor_draw.default_tex);
	}
	GLint prev_tex = 0;
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
	GLint prev_align = 4;
	glGetIntegerv(GL_UNPACK_ALIGNMENT, &prev_align);
	glBindTexture(GL_TEXTURE_2D, c->cursor_draw.default_tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
	glTexImage2D(GL_TEXTURE_2D, 0, gl_has_srgb_decode_ext() ? GL_SRGB8_ALPHA8 : GL_RGBA8, (GLsizei)look->w,
	             (GLsizei)look->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, look->rgba);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glPixelStorei(GL_UNPACK_ALIGNMENT, prev_align);
	glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
	c->cursor_draw.default_gen = look->generation;
	c->cursor_draw.default_uploaded = true;
	return true;
}

/*!
 * Draw the requested cursor into every tile of the bound atlas framebuffer.
 *
 * @return true if anything was drawn (the caller republishes the compose
 *         target).
 */
static bool
gl_cursor_draw(struct comp_gl_compositor *c,
               const struct u_cursor_draw_request *req_in,
               uint32_t zones_target_w,
               uint32_t zones_target_h)
{
	// #1949: a zone request's views are zone-normalised - re-express them in
	// the tile the way the zone's own layer is placed, and clip to the zone.
	// #1952: every way out that draws nothing reports why (the state
	// tracker then reports willDraw = false at the next locate).
	struct u_cursor_draw_request zreq = *req_in;
	const struct u_cursor_draw_request *req = &zreq;
	float clip[4];
	if (!u_cursor_draw_into_zone(&zreq, zones_target_w, zones_target_h, clip)) {
		u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_ZONE_UNPLACEABLE);
		return false;
	}
	if (!gl_cursor_ensure_program(c)) {
		u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_NO_PIPELINE);
		return false;
	}
	// Panel pixel pitch (metres per backing pixel) and the OS point.
	if (!c->sys_info_set || c->sys_info.display_pixel_height == 0 || !(c->sys_info.display_height_m > 0.0f)) {
		u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_NO_DISPLAY_INFO);
		return false;
	}
	const float m_per_px = c->sys_info.display_height_m / (float)c->sys_info.display_pixel_height;
	const float backing_scale = comp_cursor_look_backing_scale();
	const float m_per_pt = m_per_px * backing_scale;
	// The canvas the Kooima views were built for: the window's client area.
	uint32_t canvas_px_w = 0;
	uint32_t canvas_px_h = 0;
	struct xrt_window_metrics wm;
	if (comp_gl_compositor_get_window_metrics(&c->base.base, &wm) && wm.valid) {
		canvas_px_w = wm.window_pixel_width;
		canvas_px_h = wm.window_pixel_height;
	}
	if (canvas_px_w == 0 || canvas_px_h == 0) {
		canvas_px_w = c->eff_cols * c->eff_tile_w;
		canvas_px_h = c->eff_rows * c->eff_tile_h;
	}
	// The panel px that 0..1 of the (now tile-normalised) views span: the
	// window for a zone request, else the canvas (ADR-046 B.7 ghost offset).
	const float tile_px_w = (float)(req->zone_valid ? zones_target_w : canvas_px_w);
	const float tile_px_h = (float)(req->zone_valid ? zones_target_h : canvas_px_h);
	canvas_px_h = u_cursor_draw_canvas_px_h(req, canvas_px_h); // a zone's own height
	if (canvas_px_h == 0) {
		u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_NO_DISPLAY_INFO);
		return false;
	}
	const float canvas_h_m = (float)canvas_px_h * m_per_px;

	GLuint tex = 0;
	float aspect, hot_u, hot_v, size_m;
	bool premul;
	bool flip_v;
	if (req->image != NULL) {
		struct comp_gl_swapchain *gsc = gl_swapchain(req->image);
		if (req->image_index >= gsc->image_count || gsc->info.height == 0) {
			u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_SPRITE_UNUSABLE);
			return false;
		}
		if (gsc->target != GL_TEXTURE_2D) {
			u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_SPRITE_UNUSABLE);
			if (!c->cursor_draw.warned_array) {
				c->cursor_draw.warned_array = true;
				U_LOG_W(
				    "cursor_draw: a layered (arraySize > 1) GL sprite swapchain is not drawn yet "
				    "(one-time warning)");
			}
			return false;
		}
		tex = gsc->textures[req->image_index];
		aspect = (float)gsc->info.width / (float)gsc->info.height;
		hot_u = req->hot_u;
		hot_v = req->hot_v;
		size_m = req->size_m > 0.0f ? req->size_m : U_CURSOR_DRAW_DEFAULT_POINTS * m_per_pt;
		premul = false; // spec: the app's sprite is STRAIGHT alpha
		// A GL app's image is bottom-up (its last row is its top), as GL
		// renders it - same rule as the Metal compositor's GL-source flip.
		flip_v = true;
	} else {
		if (!gl_cursor_update_default(c, backing_scale)) {
			u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_DEFAULT_LOOK);
			return false;
		}
		tex = c->cursor_draw.default_tex;
		aspect = c->cursor_draw.look.aspect;
		hot_u = c->cursor_draw.look.hot_u;
		hot_v = c->cursor_draw.look.hot_v;
		size_m = req->size_m > 0.0f ? req->size_m : c->cursor_draw.look.height_pt * m_per_pt;
		premul = true;  // the look's pixels are premultiplied
		flip_v = false; // uploaded top row first
	}
	const float height = size_m / canvas_h_m; // sprite height, in units

	// Mono content fills the whole content region; otherwise view i owns
	// tile i of the effective grid (#542), placed bottom-left-origin (#1625).
	const uint32_t cols = c->eff_cols > 0 ? c->eff_cols : 1;
	const uint32_t rows = c->eff_rows > 0 ? c->eff_rows : 1;
	const bool mono = c->eff_views <= 1;
	const uint32_t tiles = mono ? 1 : cols * rows;
	const uint32_t n = req->view_count < tiles ? req->view_count : tiles;
	if (n == 0 || c->eff_tile_w == 0 || c->eff_tile_h == 0) {
		u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_NO_TILES);
		return false;
	}
	if (req->report_only) {
		// #1952: every check passed; the app shows its OS cursor this
		// frame, so report "would draw" and draw nothing.
		u_cursor_draw_report_drew(req_in);
		return false;
	}

	// ADR-046 B.7: soften with lift against crosstalk - blur and opacity
	// both exactly off on the glass (ghost 0, d 0), so an on-glass frame
	// takes the crisp program, bit-identical to the unsoftened draw. The
	// blur cap follows the DRAWN sprite: its height in panel px.
	const struct u_cursor_soften soften =
	    u_cursor_draw_soften_sized(req->disparity, u_cursor_draw_ghost_px(req, tile_px_w, tile_px_h),
	                               height * tile_px_h, comp_cursor_soften_params());
	const bool soft = (soften.blur_px > 0.0f || soften.alpha < 1.0f) && gl_cursor_ensure_soft_program(c);

	GLint prev_viewport[4];
	glGetIntegerv(GL_VIEWPORT, prev_viewport);
	GLint prev_scissor[4];
	glGetIntegerv(GL_SCISSOR_BOX, prev_scissor);

	glUseProgram(soft ? c->cursor_draw.program_soft : c->cursor_draw.program);
	glBindVertexArray(c->vao_empty);
	glActiveTexture(GL_TEXTURE0);
	gl_bind_layer_source(GL_TEXTURE_2D, tex, c->compose_active);
	glUniform1i(soft ? c->cursor_draw.loc_soft_tex : c->cursor_draw.loc_tex, 0);
	glEnable(GL_BLEND);
	glBlendFuncSeparate(premul ? GL_ONE : GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
	// The scissor is mandatory: a cursor at a tile edge must not spill into
	// the neighbour view (the DP would weave it into the wrong eye).
	glEnable(GL_SCISSOR_TEST);

	uint32_t drawn = 0;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t bx = 0, by = 0, bw = cols * c->eff_tile_w, bh = rows * c->eff_tile_h;
		if (!mono) {
			u_tiling_view_origin_gl(i, cols, rows, c->eff_tile_w, c->eff_tile_h, &bx, &by);
			bw = c->eff_tile_w;
			bh = c->eff_tile_h;
		}
		gl_atlas_viewport(c, (GLint)bx, (GLint)by, (GLsizei)bw, (GLsizei)bh);
		// Clipped to the zone in a zones frame (#1949): the clip is
		// top-left-origin, the tile box bottom-left.
		const GLint sx0 = (GLint)bx + (GLint)lroundf(clip[0] * (float)bw);
		const GLint sx1 = (GLint)bx + (GLint)lroundf((clip[0] + clip[2]) * (float)bw);
		const GLint sy0 = (GLint)by + (GLint)lroundf((1.0f - clip[1] - clip[3]) * (float)bh);
		const GLint sy1 = (GLint)by + (GLint)lroundf((1.0f - clip[1]) * (float)bh);
		if (sx1 <= sx0 || sy1 <= sy0) {
			continue;
		}
		gl_atlas_scissor(c, sx0, sy0, (GLsizei)(sx1 - sx0), (GLsizei)(sy1 - sy0));

		float xy[4][2];
		u_cursor_draw_corners(&req->view[i], height, aspect, hot_u, hot_v, xy);
		// Padded by the blur radius (a no-op at radius 0: the corners come
		// back unchanged and uv spans 0..1), hotspot unmoved.
		struct u_cursor_soften_quad sq;
		u_cursor_draw_soften_quad(xy, tile_px_w, tile_px_h, soft ? soften.blur_px : 0.0f, &sq);
		float corners[4][4];
		for (int k = 0; k < 4; k++) {
			// Tile-normalised, y DOWN -> GL NDC, y UP.
			corners[k][0] = sq.corners[k][0] * 2.0f - 1.0f;
			corners[k][1] = 1.0f - sq.corners[k][1] * 2.0f;
			corners[k][2] = sq.uv[k][0];
			corners[k][3] = flip_v ? 1.0f - sq.uv[k][1] : sq.uv[k][1];
		}
		if (soft) {
			glUniform4fv(c->cursor_draw.loc_soft_corners, 4, &corners[0][0]);
			glUniform4f(c->cursor_draw.loc_soft_params, sq.radius_uv[0], sq.radius_uv[1], soften.alpha,
			            premul ? 0.0f : 1.0f);
		} else {
			glUniform4fv(c->cursor_draw.loc_corners, 4, &corners[0][0]);
		}
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		drawn++;
	}
	if (drawn > 0) {
		u_cursor_draw_report_drew(req_in);
	} else {
		u_cursor_draw_report_refused(req_in, U_CURSOR_DRAW_REFUSAL_NO_TILES);
	}

	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_BLEND);
	glBlendFunc(GL_ONE, GL_ZERO);
	glScissor(prev_scissor[0], prev_scissor[1], prev_scissor[2], prev_scissor[3]);
	glViewport(prev_viewport[0], prev_viewport[1], prev_viewport[2], prev_viewport[3]);
	glBindTexture(GL_TEXTURE_2D, 0);
	glUseProgram(0);

	if (!c->cursor_draw.announced && drawn > 0) {
		c->cursor_draw.announced = true;
		U_LOG_W(
		    "cursor_draw: GL compositor drawing the cursor (%s, %.1f mm tall, %u view(s), %s; ADR-046 "
		    "Amendment 2 B, one-time notice)",
		    req->image != NULL ? "app sprite" : "default look", size_m * 1000.0f, n,
		    c->compose_active ? "linear compose target" : "encoded atlas");
	}
	return true;
}

/*
 *
 * XR_DXR_cursor_depth v7 - measured disparity (ADR-046 Amendment 3).
 *
 * At a requested commit (compositor context current, before any of the
 * frame's drawing) the two outermost views' footprint patches are read with
 * glReadPixels into a pixel-pack buffer - RGBA8, whatever the swapchain's
 * format, the driver converts - and a fence is inserted. A later commit that
 * finds the fence signalled (glClientWaitSync with a zero timeout, never a
 * wait) maps the buffer, runs the shared CPU matcher and publishes the answer.
 * GL images are stored bottom-up: the plan counts rows from the bottom.
 *
 */

static void
gl_cursor_measure_harvest(struct comp_gl_compositor *c)
{
	for (uint32_t s = 0; s < 3; s++) {
		if (c->cursor_measure.fence[s] == NULL) {
			continue;
		}
		const GLenum st = glClientWaitSync(c->cursor_measure.fence[s], 0, 0);
		if (st == GL_TIMEOUT_EXPIRED) {
			continue; // still in flight: look again next commit
		}
		glDeleteSync(c->cursor_measure.fence[s]);
		c->cursor_measure.fence[s] = NULL;
		c->cursor_measure.in_flight--;
		if (st == GL_WAIT_FAILED) {
			continue;
		}
		GLint prev_pack_buf = 0;
		glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prev_pack_buf);
		glBindBuffer(GL_PIXEL_PACK_BUFFER, c->cursor_measure.pbo[s]);
		const uint8_t *base = (const uint8_t *)glMapBufferRange(
		    GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)c->cursor_measure.meta[s].view_bytes * 2, GL_MAP_READ_BIT);
		if (base != NULL) {
			const struct u_cursor_measure_patch pa = {base, c->cursor_measure.meta[s].pitch,
			                                          U_CURSOR_MEASURE_FORMAT_RGBA8};
			const struct u_cursor_measure_patch pb = {base + c->cursor_measure.meta[s].view_bytes,
			                                          c->cursor_measure.meta[s].pitch,
			                                          U_CURSOR_MEASURE_FORMAT_RGBA8};
			struct u_cursor_measure_result res;
			const uint64_t t0 = os_monotonic_get_ns();
			const bool ok = u_cursor_measure_run(&c->cursor_measure.meta[s].req, &c->cursor_measure.meta[s].plan,
			                                     &pa, &pb, &c->cursor_measure.cache, &res);
			const uint64_t cpu_ns = os_monotonic_get_ns() - t0;
			glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
			if (ok) {
				os_mutex_lock(&c->cursor_measure_mutex);
				if (res.tag > c->cursor_measure.result.tag) {
					c->cursor_measure.result = res;
				}
				os_mutex_unlock(&c->cursor_measure_mutex);
				c->cursor_measure.stat_n++;
				c->cursor_measure.stat_reused += res.reused ? 1 : 0;
				c->cursor_measure.stat_cpu_ns += cpu_ns;
				if (cpu_ns > c->cursor_measure.stat_cpu_max_ns) {
					c->cursor_measure.stat_cpu_max_ns = cpu_ns;
				}
				if (c->cursor_measure.stat_n >= 120) {
					U_LOG_I("cursor_measure: %u measured (%u reused) - CPU match avg %.3f ms max %.3f ms; "
					        "last: %s %.2f px (matched %u, L-R rejected %u)",
					        c->cursor_measure.stat_n, c->cursor_measure.stat_reused,
					        (double)c->cursor_measure.stat_cpu_ns / c->cursor_measure.stat_n * 1e-6,
					        (double)c->cursor_measure.stat_cpu_max_ns * 1e-6,
					        res.confident ? "confident" : "no content", res.disparity_px, res.matched,
					        res.lr_rejected);
					c->cursor_measure.stat_n = c->cursor_measure.stat_reused = 0;
					c->cursor_measure.stat_cpu_ns = c->cursor_measure.stat_cpu_max_ns = 0;
				}
			}
		}
		glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)prev_pack_buf);
	}
}

static void
gl_cursor_measure_sample(struct comp_gl_compositor *c, const struct u_cursor_measure_request *req)
{
	struct comp_layer *layer = NULL;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		const enum xrt_layer_type t = c->layer_accum.layers[i].data.type;
		if (t == XRT_LAYER_PROJECTION || t == XRT_LAYER_PROJECTION_DEPTH) {
			layer = &c->layer_accum.layers[i];
			break;
		}
	}
	if (layer == NULL) {
		return;
	}
	struct comp_gl_swapchain *gsc[U_CURSOR_DEPTH_PATCH_VIEWS];
	const struct xrt_sub_image *sub[U_CURSOR_DEPTH_PATCH_VIEWS];
	for (uint32_t i = 0; i < U_CURSOR_DEPTH_PATCH_VIEWS; i++) {
		const uint32_t vi = req->view_index[i];
		if (vi >= layer->data.view_count || layer->sc_array[vi] == NULL) {
			return;
		}
		gsc[i] = gl_swapchain(layer->sc_array[vi]);
		sub[i] = &layer->data.proj.v[vi].sub;
		if (sub[i]->image_index >= gsc[i]->image_count || gsc[i]->textures[sub[i]->image_index] == 0) {
			return;
		}
		if (sub[i]->rect.offset.w < 0 || sub[i]->rect.offset.h < 0 ||
		    (uint32_t)(sub[i]->rect.offset.w + sub[i]->rect.extent.w) > gsc[i]->info.width ||
		    (uint32_t)(sub[i]->rect.offset.h + sub[i]->rect.extent.h) > gsc[i]->info.height) {
			return;
		}
	}
	if (sub[0]->rect.extent.w != sub[1]->rect.extent.w || sub[0]->rect.extent.h != sub[1]->rect.extent.h) {
		return;
	}
	struct u_cursor_measure_plan plan;
	if (!u_cursor_measure_make_plan(req, sub[0]->rect.extent.w, sub[0]->rect.extent.h, true, &plan)) {
		return;
	}
	const uint32_t s = c->cursor_measure.next_slot;
	if (c->cursor_measure.fence[s] != NULL) {
		return; // the GPU is three copies behind: skip a frame rather than stall
	}
	const uint32_t pitch = (uint32_t)plan.w * 4;
	const uint32_t view_bytes = pitch * (uint32_t)plan.h;
	const GLsizeiptr need = (GLsizeiptr)view_bytes * U_CURSOR_DEPTH_PATCH_VIEWS;

	GLint prev_read_fbo = 0, prev_pack_buf = 0, prev_pack_align = 4, prev_pack_row = 0;
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &prev_read_fbo);
	glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &prev_pack_buf);
	glGetIntegerv(GL_PACK_ALIGNMENT, &prev_pack_align);
	glGetIntegerv(GL_PACK_ROW_LENGTH, &prev_pack_row);

	if (c->cursor_measure.fbo == 0) {
		// First real request: the only objects this feature creates.
		glGenFramebuffers(1, &c->cursor_measure.fbo);
	}
	if (c->cursor_measure.pbo[s] == 0) {
		glGenBuffers(1, &c->cursor_measure.pbo[s]);
	}
	glBindBuffer(GL_PIXEL_PACK_BUFFER, c->cursor_measure.pbo[s]);
	if (c->cursor_measure.pbo_size[s] < need) {
		glBufferData(GL_PIXEL_PACK_BUFFER, need, NULL, GL_STREAM_READ);
		c->cursor_measure.pbo_size[s] = need;
	}
	glPixelStorei(GL_PACK_ALIGNMENT, 4);
	glPixelStorei(GL_PACK_ROW_LENGTH, 0);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, c->cursor_measure.fbo);
	bool ok = true;
	for (uint32_t i = 0; i < U_CURSOR_DEPTH_PATCH_VIEWS && ok; i++) {
		const GLuint tex = gsc[i]->textures[sub[i]->image_index];
		if (gsc[i]->target == GL_TEXTURE_2D_ARRAY) {
			glFramebufferTextureLayer(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tex, 0,
			                          (GLint)sub[i]->array_index);
		} else {
			glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
		}
		glReadBuffer(GL_COLOR_ATTACHMENT0);
		if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
			ok = false;
			break;
		}
		glReadPixels(sub[i]->rect.offset.w + plan.x, sub[i]->rect.offset.h + plan.y, plan.w, plan.h, GL_RGBA,
		             GL_UNSIGNED_BYTE, (void *)(uintptr_t)((size_t)i * view_bytes));
	}
	glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)prev_read_fbo);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)prev_pack_buf);
	glPixelStorei(GL_PACK_ALIGNMENT, prev_pack_align);
	glPixelStorei(GL_PACK_ROW_LENGTH, prev_pack_row);
	if (!ok) {
		return;
	}
	c->cursor_measure.fence[s] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	if (c->cursor_measure.fence[s] == NULL) {
		return;
	}
	c->cursor_measure.in_flight++;
	c->cursor_measure.next_slot = (s + 1) % 3;
	c->cursor_measure.meta[s].req = *req;
	c->cursor_measure.meta[s].plan = plan;
	c->cursor_measure.meta[s].pitch = pitch;
	c->cursor_measure.meta[s].view_bytes = view_bytes;
	if (!c->cursor_measure.announced) {
		c->cursor_measure.announced = true;
		U_LOG_W("cursor_measure: GL compositor reading a %dx%d px patch per view (%u bytes) for the "
		        "measured-disparity cursor (ADR-046 Amendment 3, first request)",
		        plan.w, plan.h, view_bytes);
	}
}

void
comp_gl_compositor_set_cursor_measure_request(struct xrt_compositor *xc, const struct u_cursor_measure_request *req)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	c->cursor_measure.req = *req;
}

bool
comp_gl_compositor_get_cursor_measure_result(struct xrt_compositor *xc, struct u_cursor_measure_result *out)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	os_mutex_lock(&c->cursor_measure_mutex);
	*out = c->cursor_measure.result;
	os_mutex_unlock(&c->cursor_measure_mutex);
	return out->valid;
}

void
comp_gl_compositor_set_cursor_draw_request(struct xrt_compositor *xc, const struct u_cursor_draw_request *req)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	c->cursor_draw.req = *req;
}

#ifdef XRT_BUILD_DRIVER_QWERTY
/*!
 * One path for the runtime's mode keys (ADR-065): V (@p toggle) and '0' / '1'
 * (@p selected). A digit does exactly what V does for the same target: the
 * #1499 fill check, the active-index write (which the state tracker turns into
 * XrEventDataRenderingModeChangedDXR), OUTPUT_MODE for a driver that
 * implements it, and the hardware 2D/3D request a driver that does NOT
 * implement OUTPUT_MODE needs to switch at all. Before, a digit only set
 * OUTPUT_MODE, so on such a driver '0' / '1' did nothing.
 */
static void
gl_apply_mode_key(struct comp_gl_compositor *c, bool toggle, int selected, bool qwerty_force_2d)
{
	struct xrt_device *head = c->xsysd->static_roles.head;
	const bool have_table = head != NULL && head->hmd != NULL;
	const struct u_rendering_mode_key_decision d = u_rendering_modes_decide_key(
	    have_table ? head->rendering_modes : NULL, have_table ? head->rendering_mode_count : 0,
	    have_table ? head->hmd->active_rendering_mode_index : 0, toggle, (int32_t)selected, qwerty_force_2d,
	    c->mode_fill_views);
	switch (d.action) {
	case U_RENDERING_MODE_KEY_APPLY:
		head->hmd->active_rendering_mode_index = d.target;
		xrt_device_set_property(head, XRT_DEVICE_PROPERTY_OUTPUT_MODE, (int32_t)d.target);
		comp_gl_compositor_request_display_mode(&c->base.base, d.want_3d);
		break;
	case U_RENDERING_MODE_KEY_REFUSED:
		u_rendering_modes_log_key_refused(&head->rendering_modes[d.target], c->mode_fill_views);
		break;
	case U_RENDERING_MODE_KEY_HARDWARE_ONLY: comp_gl_compositor_request_display_mode(&c->base.base, d.want_3d); break;
	case U_RENDERING_MODE_KEY_NOTHING:
	default: break;
	}
}
#endif

/*!
 * The frame path proper. Runs with c->mutex HELD — see the locking wrapper
 * below. Keeps its early returns, which is why the lock lives in the wrapper.
 */
static xrt_result_t
gl_compositor_layer_commit_locked(struct xrt_compositor *xc, xrt_graphics_sync_handle_t sync_handle)
{
	struct comp_gl_compositor *c = gl_comp(xc);

	// Capture-intent poll — see u_capture_intent.h. Consumed at the
	// projection-done boundary (PROJECTION_ONLY) or end of frame
	// (POST_COMPOSE).
	u_capture_intent_poll(&c->capture_intent, &c->mcp_capture);

	// Frame timing
	uint64_t now_ns = os_monotonic_get_ns();
	float dt = (c->last_frame_ns > 0) ? (float)(now_ns - c->last_frame_ns) / 1e9f : 0.016f;
	c->last_frame_ns = now_ns;

	if (c->layer_accum.layer_count == 0) {
		return XRT_SUCCESS;
	}

	// #439 Phase 3 — detect Local2D layers once per frame; drives the
	// post-weave masked composite (the GL leg's consumer path).
	// XR_DXR_display_zones: the zones-frame flag is resolved in the same
	// scan (one coherent per-frame decision).
	c->local_2d_last_frame = false;
	c->zones_frame = false;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		if (c->layer_accum.layers[i].data.type == XRT_LAYER_LOCAL_2D) {
			c->local_2d_last_frame = true;
		} else if (c->layer_accum.layers[i].data.type == XRT_LAYER_ZONE_3D) {
			c->zones_frame = true;
		}
	}

	/*
	 * XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B). ZERO COST UNLESS
	 * REQUESTED: one field test, false for every session that never chained
	 * XrCursorDepthDrawInfoDXR. The request covers this commit only.
	 */
	struct u_cursor_draw_request cursor_req = {};
	bool cursor_pending = false;
	c->cursor_draw.pending = false;
	if (c->cursor_draw.req.requested) {
		cursor_req = c->cursor_draw.req;
		c->cursor_draw.req.requested = false;
		// A zones frame draws only a zone request (#1949; the state tracker
		// sends nothing else there) and vice versa; belt and braces. #1952:
		// a refusal is reported (the request's report starts out as "never
		// reached the cursor pass", so an early-out frame refused too).
		if (c->zones_frame != cursor_req.zone_valid) {
			u_cursor_draw_report_refused(&cursor_req, U_CURSOR_DRAW_REFUSAL_ZONE_MISMATCH);
		} else if (!u_cursor_draw_should_draw(&cursor_req)) {
			u_cursor_draw_report_refused(&cursor_req, U_CURSOR_DRAW_REFUSAL_INVALID_REQUEST);
		} else {
			cursor_pending = !comp_cursor_draw_debug_refuse(&cursor_req);
		}
		c->cursor_draw.pending = cursor_pending;
		c->cursor_draw.pending_source_srgb =
		    cursor_req.image == NULL || gl_swapchain_is_srgb(gl_swapchain(cursor_req.image));
	}

	// Save previous GL context and switch to compositor's
#ifdef XRT_OS_WINDOWS
	HDC prev_hdc = wglGetCurrentDC();
	HGLRC prev_hglrc = wglGetCurrentContext();
	if (!gl_make_current_checked("layer_commit", c->hdc, c->hglrc)) {
		// Without our context every GL call below would act on the APP's
		// objects. Drop this frame; the caller still has its own context.
		return XRT_SUCCESS;
	}
#elif defined(__APPLE__)
	CGLContextObj prev_cgl_ctx = CGLGetCurrentContext();
	comp_gl_window_macos_make_current(c->macos_window);
#endif

	// Save and set GL state — the app may have left depth test, blend, etc. on
	GLboolean prev_depth_test = glIsEnabled(GL_DEPTH_TEST);
	GLboolean prev_blend = glIsEnabled(GL_BLEND);
	GLboolean prev_cull_face = glIsEnabled(GL_CULL_FACE);
	GLboolean prev_scissor_test = glIsEnabled(GL_SCISSOR_TEST);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_BLEND);
	glDisable(GL_CULL_FACE);
	glDisable(GL_SCISSOR_TEST);

	// #2317 P3: this frame paints the atlas top-down only if the hub takes it.
	c->atlas_top_down = false;
#ifdef XRT_GL_HUB
	/*
	 * The hub carries the atlas only. A Local2D layer (its over-flatten and its
	 * 2D-under backdrop), a display-zones frame or an authored zone mask needs
	 * planes the GL leg keeps in plain GL textures, so the session RETIRES to
	 * the native legs before this frame is composed — never a frame without
	 * its 2D (ADR-059 decision 5).
	 */
	if (c->hub.active && (c->local_2d_last_frame || c->zones_frame ||
	                      (c->active_zone_mask != NULL && c->active_zone_mask->submitted))) {
		gl_hub_retire(c, COMP_HUB_REASON_PLANES_UNSUPPORTED_GL,
		              "the D3D11 hub cannot carry this session's 2D planes (the GL flatten scratches are not "
		              "D3D11-shareable)");
	} else if (c->hub.dp_owed) {
		gl_hub_retry_dp(c);
	} else {
		// #3118: the hub follows the window's screen, at this frame boundary.
		gl_hub_rehome_locked(c);
	}
	// #2342 P2c: the hub is this frame's POST-compose capture site; a
	// projection-only intent stays with the native projection-done point.
	if (c->hub.active && c->capture_intent.pending && c->capture_intent.mode == MCP_CAPTURE_MODE_POST_COMPOSE) {
		if (c->hub.capture.pending) {
			u_capture_intent_complete(&c->hub.capture, &c->mcp_capture, false);
		}
		c->hub.capture = c->capture_intent;
		c->capture_intent.pending = false;
	}
#endif
	// XR_DXR_cursor_depth v7 (ADR-046 Amendment 3). ZERO COST UNLESS
	// REQUESTED: two field tests, both false for every session that never
	// chained the measured-disparity source. Read before any of this frame's
	// drawing, so the cursor sprite never reaches the copy.
	if (c->cursor_measure.req.requested || c->cursor_measure.in_flight > 0) {
		gl_cursor_measure_harvest(c);
		if (u_cursor_measure_should_sample(&c->cursor_measure.req)) {
			gl_cursor_measure_sample(c, &c->cursor_measure.req);
		}
		c->cursor_measure.req.requested = false;
	}
	// #1610: the write-side half of the colour decision, and PASS state — the
	// atlas pass below turns it on for the frames that paint the private
	// GL_SRGB8_ALPHA8 compose target. Stated here so no individual draw has to
	// (the quad draw used to), and so every pass that follows the atlas one
	// finds it off.
	glDisable(GL_FRAMEBUFFER_SRGB);

	// Runtime mode keys (ADR-065): V toggles 2D <-> 3D, '0' / '1' select mode
	// 0 / 1. One path for both (u_rendering_modes_decide_key).
#ifdef XRT_BUILD_DRIVER_QWERTY
	if (c->xsysd != NULL) {
		bool force_2d = false;
		if (qwerty_check_display_mode_toggle(c->xsysd->xdevs, c->xsysd->xdev_count, &force_2d)) {
			gl_apply_mode_key(c, true, -1, force_2d);
		}

		// Legacy apps (no XR_DXR_display_info) only support the V toggle
		// between mode 0 (2D) and mode 1 (3D) — skip direct mode selection.
		if (!c->legacy_app_tile_scaling) {
			int render_mode = -1;
			if (qwerty_check_rendering_mode_change(c->xsysd->xdevs, c->xsysd->xdev_count, &render_mode)) {
				gl_apply_mode_key(c, false, render_mode, false);
			}
		}
	}
#endif

	// XR_DXR_display_zones hardware leg (P4). Zone-capable DP: the per-frame
	// wish publish at the end of this commit drives the per-region switch —
	// skip the global fallback. Legacy DP (no zone slots): tier-1 fallback —
	// "any zone active => request 3D" once on the rising edge, no forced 2D
	// on the falling edge. (After the context switch above — same context
	// contract as the V-key toggle's request_display_mode call.)
	if (c->zones_frame && !c->zones_mode_requested && !gl_zone_dp_supported(c)) {
		c->zones_mode_requested = true;
		comp_gl_compositor_request_display_mode(&c->base.base, true);
	} else if (!c->zones_frame) {
		c->zones_mode_requested = false;
	}

	// Reset this frame's resolved wish texture — gl_composite_local_2d sets
	// it in zones frames; a stale name from an earlier frame must never
	// publish. (zone_publish_w/h persist as the previous raster's dims for
	// the auto-wish seq dirty-check.)
	c->zone_publish_tex = 0;

	/*
	 * THE active mode for this frame: read ONCE, after the key paths above
	 * (which may move it), and used by the sync below and the zero-copy
	 * recipe, so a write from the app's xrRequestDisplayRenderingModeDXR
	 * thread between the two cannot give the frame two different modes.
	 */
	const struct xrt_rendering_mode *frame_mode = NULL;
	uint32_t frame_slot = 0;
	if (c->xdev != NULL && c->xdev->hmd != NULL) {
		const uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
		frame_slot = idx;
		if (idx < c->xdev->rendering_mode_count) {
			frame_mode = &c->xdev->rendering_modes[idx];
		}
	}
#ifdef XRT_OS_WINDOWS
	/*
	 * ADR-047 Amendment 10: the view size follows the window's screen. When
	 * the window is on (or across) other screens, the atlas is laid out and
	 * sized from the table its app was told (the effective table, published
	 * by the last weave) - the session's tiles and view scale are the head
	 * screen's only while the window is on it. The lens state stays the
	 * app's (its slot's): only the geometry is overlaid.
	 */
	struct xrt_rendering_mode frame_mode_eff;
#ifdef XRT_GL_HUB
	if (c->hub.split != NULL) {
		comp_hub_d3d11_set_view_size_policy(c->hub.split, !c->legacy_app_tile_scaling, c->mode_fill_views);
	}
#endif
	if (frame_mode != NULL && !c->legacy_app_tile_scaling) {
		struct xrt_effective_mode_table eff;
		bool have_eff = false;
#ifdef XRT_GL_HUB
		if (c->hub.active && c->hub.split != NULL) {
			have_eff = comp_hub_d3d11_get_effective_table(c->hub.split, &eff);
		} else
#endif
		    if (c->segments != NULL) {
			have_eff = comp_gl_segments_get_effective_table(c->segments, &eff);
		}
		if (have_eff && comp_segments_view_size_overlay_mode(frame_mode, &eff, frame_slot, &frame_mode_eff)) {
			frame_mode = &frame_mode_eff;
		}
	}
#else
	(void)frame_slot;
#endif

	// Sync hardware_display_3d, tile layout, and per-view dimensions
	// from the frame's active mode (MUST be before zero-copy check and blit)
	if (frame_mode != NULL) {
		{
			const struct xrt_rendering_mode *mode = frame_mode;
			c->hardware_display_3d = mode->hardware_display_3d;
			if (mode->tile_columns > 0) {
				c->tile_columns = mode->tile_columns;
				c->tile_rows = mode->tile_rows;
			}
			// Sync view dims from active mode every frame — needed for
			// correct crop before DP and correct blit UV calculation.
			// Legacy apps: view dims are fixed at compromise scale, skip.
			if (!c->legacy_app_tile_scaling && mode->view_width_pixels > 0) {
				c->view_width = mode->view_width_pixels;
				c->view_height = mode->view_height_pixels;
#if defined(XRT_OS_WINDOWS) || defined(__APPLE__)
				if (!c->owns_window || c->zones_frame) {
					// Handle app: window may be smaller than the display,
					// so scale view dims to the actual window client area
					// (matches the D3D11/D3D12 path) — keeps the atlas content
					// region, DP input, and atlas capture at window resolution.
					// Bound texture session: the target's rect (ADR-060).
					uint32_t win_w = 0, win_h = 0;
#ifdef XRT_OS_WINDOWS
					if (!gl_client_geometry(c, &win_w, &win_h, NULL)) {
						win_w = 0;
						win_h = 0;
					}
#else
					comp_gl_window_macos_get_dimensions(c->macos_window, &win_w, &win_h);
#endif
					if (win_w > 0 && win_h > 0) {
						u_tiling_compute_canvas_view(mode, win_w, win_h,
						                             &c->view_width, &c->view_height);
						// The GL atlas is allocated once at the worst case and
						// never grows (u_tiling_tile_layout_needs_atlas_grow), so
						// a client area larger than the display must not ask for
						// a grid wider than it: on the D3D11 hub such a frame is
						// refused (COPY EXTENT MISMATCH, the picture stands
						// still), on the GL legs it is clipped (#3177).
						if (u_tiling_cap_view_to_swapchain(mode->tile_columns, mode->tile_rows,
						                                   c->atlas_tex_width, c->atlas_tex_height,
						                                   &c->view_width, &c->view_height) &&
						    !c->view_cap_clamp_warned) {
							c->view_cap_clamp_warned = true;
							U_LOG_W("GL view size capped to %ux%u: the window (%ux%u) asks for more than "
							        "the %ux%u atlas holds on a %ux%u grid (#3177; logged once)",
							        c->view_width, c->view_height, win_w, win_h, c->atlas_tex_width,
							        c->atlas_tex_height, mode->tile_columns, mode->tile_rows);
						}
					}
				}
#endif
			}
		}
	}

	// HUD is rendered in the window-mode present path (after weave, before swap)

	// Per-frame effective CONTENT layout (#542): tile grid/dims from the
	// SUBMISSION, decoupled from the hardware weave-state. Feeds the blit
	// passes, both DP crop helpers, the atlas dump, and the capture path —
	// they must all agree on the frame's geometry.
	gl_compute_effective_layout(c);

	// #1610: frame-local, and cleared BEFORE the zero-copy probe so it can never
	// carry a previous frame's answer into a frame that paints nothing.
	c->compose_active = false;

	// Multi-screen M3: the routing the app's last xrLocateViews handed out,
	// snapshotted once for this frame. A routed frame paints each tile as a
	// mosaic (every segment's own view at its rect) and is never zero-copy.
	struct xrt_segment_view_routing seg_route;
	memset(&seg_route, 0, sizeof(seg_route));
	bool seg_routed_frame = false;
#ifdef XRT_OS_WINDOWS
	os_mutex_lock(&c->seg_pub_mutex);
	seg_route = c->seg_route;
	os_mutex_unlock(&c->seg_pub_mutex);
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		const struct comp_layer *l = &c->layer_accum.layers[i];
		if (l->data.type == XRT_LAYER_PROJECTION || l->data.type == XRT_LAYER_PROJECTION_DEPTH) {
			seg_routed_frame = comp_segments_route_active(
			    &seg_route, l->data.view_count, c->eff_cols * c->eff_rows, c->eff_tile_w, c->eff_tile_h);
			break;
		}
	}
	// One INFO line per applied-routing change (a move, a resize, a mode switch).
	{
		struct xrt_segment_view_routing shown;
		memset(&shown, 0, sizeof(shown));
		if (seg_routed_frame) {
			shown = seg_route;
		}
		if (memcmp(&shown, &c->seg_route_logged, sizeof(shown)) != 0) {
			c->seg_route_logged = shown;
			if (seg_routed_frame) {
				U_LOG_I(
				    "segments: GL per-segment views routed — %u segment(s), tile %ux%u; [0] views %u+%u; [1] "
				    "views %u+%u",
				    seg_route.count, c->eff_tile_w, c->eff_tile_h, seg_route.first_view[0],
				    seg_route.view_count[0], seg_route.count > 1 ? seg_route.first_view[1] : 0,
				    seg_route.count > 1 ? seg_route.view_count[1] : 0);
			} else {
				U_LOG_I("segments: GL per-segment views no longer routed — one view set");
			}
		}
	}
#endif

	// #1883: the partition this frame's atlas is painted with (routed: the
	// routing it was located for), kept with the atlas for the segment crop.
	struct comp_segments_content seg_content;
	memset(&seg_content, 0, sizeof(seg_content));
#ifdef XRT_OS_WINDOWS
	if (seg_routed_frame) {
		comp_segments_content_from_routing(&seg_route, &seg_content);
	}
#endif

	// Zero-copy check: can we pass the app's swapchain directly to the DP?
	bool zero_copy = false;
	GLuint zc_texture = 0;
	uint32_t zc_width = 0, zc_height = 0;
	{
		const struct xrt_rendering_mode *mode = frame_mode;
		// XR_DXR_cursor_depth v5: a frame carrying a runtime-drawn cursor
		// composes into the atlas - the cursor is drawn there, never into the
		// app's own image.
		if (mode != NULL && c->layer_accum.layer_count == 1 && !seg_routed_frame && !cursor_pending &&
		    !gl_hub_active(c)) {
			struct comp_layer *layer = &c->layer_accum.layers[0];
			if (layer->data.type == XRT_LAYER_PROJECTION ||
			    layer->data.type == XRT_LAYER_PROJECTION_DEPTH) {
				uint32_t vc = mode->view_count;
				// #542 / ADR-041: the submission must COVER the mode.
				// A layer with FEWER views than the mode has tiles takes
				// the atlas path — the per-view loops below read
				// proj.v[0..vc) and would pick up slots the app never
				// wrote, and zero-copy can't re-tile a short submission.
				// `>=`, not `==`: under ADR-041 the app's view count is
				// fixed by its view configuration and its inactive tail is
				// an alias the runtime never reads, so a WIDER submission
				// is normal. u_tiling_can_zero_copy() remains the sole
				// eligibility gate (ADR-030) and inspects only the first
				// vc rects.
				bool same_sc = (vc > 0 && vc <= XRT_MAX_VIEWS && layer->data.view_count >= vc &&
				                layer->sc_array[0] != NULL);
				for (uint32_t v = 1; v < vc && same_sc; v++) {
					if (layer->sc_array[v] != layer->sc_array[0])
						same_sc = false;
				}
				if (same_sc) {
					uint32_t img_idx = layer->data.proj.v[0].sub.image_index;
					bool same_idx = true;
					for (uint32_t v = 1; v < vc; v++) {
						if (layer->data.proj.v[v].sub.image_index != img_idx) {
							same_idx = false;
							break;
						}
					}
					bool all_array_zero = same_idx;
					for (uint32_t v = 0; v < vc && all_array_zero; v++) {
						if (layer->data.proj.v[v].sub.array_index != 0)
							all_array_zero = false;
					}
					if (all_array_zero) {
						struct comp_gl_swapchain *gsc = gl_swapchain(layer->sc_array[0]);
						int32_t rxs[XRT_MAX_VIEWS], rys[XRT_MAX_VIEWS];
						uint32_t rws[XRT_MAX_VIEWS], rhs_arr[XRT_MAX_VIEWS];
						for (uint32_t v = 0; v < vc; v++) {
							rxs[v] = layer->data.proj.v[v].sub.rect.offset.w;
							rys[v] = layer->data.proj.v[v].sub.rect.offset.h;
							rws[v] = layer->data.proj.v[v].sub.rect.extent.w;
							rhs_arr[v] = layer->data.proj.v[v].sub.rect.extent.h;
						}
						// #1628: the app tiled its swapchain with glViewport,
						// whose Y origin is the BOTTOM — so its offset.y
						// counts UP, mirroring the top-origin expectation
						// every other backend submits in. Reading it
						// top-origin made view 0 and view N-1 compare equal
						// while naming opposite rows, and a zero-copy frame
						// has no crop to re-place them. No-op at rows == 1.
						if (u_tiling_can_zero_copy(vc, rxs, rys, rws, rhs_arr,
						                           gsc->info.width, gsc->info.height, mode,
						                           U_TILING_ORIGIN_BOTTOM_LEFT)) {
							/*
							 * #1589: zero-copy hands the APP'S OWN
							 * image to the display processor, which is
							 * told the atlas is ENCODED. That is only
							 * true when the app's swapchain says so. A
							 * GL_RGBA8 swapchain holds LINEAR values
							 * (ADR-021 §6), and there is no compositor
							 * pass on this branch in which to encode
							 * them — so the frame takes the atlas path
							 * instead, where the private
							 * GL_SRGB8_ALPHA8 compose target does the
							 * encode. u_tiling_can_zero_copy() remains
							 * the sole TILING gate (ADR-030); this is a
							 * colour precondition on its result, not a
							 * second eligibility rule.
							 */
							if (!gl_swapchain_is_srgb(gsc) && !c->legacy_color) {
								static bool zc_color_warned = false;
								if (!zc_color_warned) {
									zc_color_warned = true;
									U_LOG_W(
									    "[ZC] refused: reason=color_needs_encode "
									    "— a UNORM swapchain is scene-linear and "
									    "owes the sRGB encode, which only the "
									    "compose path can apply (#1589)");
								}
							} else {
								zero_copy = true;
								zc_texture = gsc->textures[img_idx];
								zc_width = gsc->info.width;
								zc_height = gsc->info.height;
							}
						}
					}
				}
			}
		}
	}

	// #1628: record the frame's capture SOURCE = exactly what the DP will
	// receive. On a zero-copy frame the renderer atlas below is never painted,
	// so every capture site must read the app's swapchain instead or it shows
	// the previous frame. Mirrors vk_native's capture_src_image_u64. Set BEFORE
	// any capture site runs, and unconditionally, so it can never go stale.
	if (zero_copy) {
		c->capture_src_texture = zc_texture;
		c->capture_src_width = zc_width;
		c->capture_src_height = zc_height;
	} else {
		c->capture_src_texture = c->atlas_texture;
		c->capture_src_width = c->atlas_tex_width;
		c->capture_src_height = c->atlas_tex_height;
	}

	// --- Step 1: Render layers into atlas texture (skip if zero-copy) ---
	if (!zero_copy) {
#ifdef XRT_GL_HUB
	// #2317 P3: the atlas is the hub's deposit — wait out the hub's last read,
	// then paint top-down.
	if (c->hub.active) {
		gl_hub_begin_atlas(c);
	}
#endif
	/*
	 * #1589/#1610 — which target do this frame's layers paint?
	 *
	 * The shipping case (one full-tile projection layer out of an sRGB
	 * swapchain) owes neither an encode nor a blend, so it draws straight
	 * into the atlas through the non-decoding binds: the exact call
	 * sequence, and the exact atlas bytes, as before this work. Everything
	 * else — a GL_RGBA8 source, whose values are LINEAR and owe the encode,
	 * or a second layer, which owes a LINEAR blend — goes into the private
	 * GL_SRGB8_ALPHA8 target and is copied out at the end of the pass.
	 *
	 * There is no `atlas_holds_srgb_bytes` to stamp on this leg, and that is
	 * a property of the design rather than an omission: the in-process GL
	 * compositor never calls set_atlas_encoding, so the display processor
	 * latches ENCODED — and after this change that declaration is TRUE on
	 * both branches. u_color_atlas_holds_encoded()'s two inputs are
	 * `composed_through_srgb_target || source_is_srgb`, and the fast path is
	 * only ever taken when every source IS sRGB while the compose path
	 * encodes whatever it was handed. The one case that still lies is a
	 * compose target that could not be built, which is the documented "a
	 * slightly wrong colour beats not drawing" fallback and says so in the
	 * log.
	 */
	if (!gl_frame_takes_fast_path(c)) {
		c->compose_active = gl_ensure_compose_target(c);
	}

	glBindFramebuffer(GL_FRAMEBUFFER, c->fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
	                        c->compose_active ? c->compose_texture : c->atlas_texture, 0);
	// The write-side half of the #1610 model: ON ⟹ the hardware applies the
	// sRGB OETF once, on write, and the fixed-function blender therefore
	// works in linear. OFF ⟹ the atlas is painted directly and every byte
	// passes through, as before.
	if (c->compose_active) {
		glEnable(GL_FRAMEBUFFER_SRGB);
	} else {
		glDisable(GL_FRAMEBUFFER_SRGB);
	}

	glViewport(0, 0, c->tile_columns * c->view_width, c->tile_rows * c->view_height);
	// Transparent-background apps clear their views to alpha=0; the atlas must
	// preserve that so the woven output composes through the desktop. Opaque
	// apps keep the alpha=1 clear (unchanged). The per-eye blit below must be a
	// REPLACE (blend off) so the app's alpha is written verbatim rather than
	// blended over this clear.
	// XR_DXR_display_zones (ADR-027): a zones frame composes N placed zone
	// layers into the window-spanning atlas — the unzoned area must weave to
	// nothing (transparent) so the MODE_ZONES composite (and any #803
	// feather ramp) blends toward the desktop.
	//
	// #1610: unchanged when this goes through the compose target. Black is
	// black in both spaces (the OETF fixes zero) and an sRGB attachment's
	// conversion never touches alpha, so the clear needs no colour-space
	// branch — which is half of why black was the right clear to land on.
	glClearColor(0.0f, 0.0f, 0.0f, (c->transparent_background || c->zones_frame) ? 0.0f : 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	// XR_DXR_display_zones: zone rects are client-window px and the tile
	// spans the full window in zones frames, so the zone scale target is
	// the window client area (content dims as the headless fallback).
	uint32_t zones_target_w = 0;
	uint32_t zones_target_h = 0;
	if (c->zones_frame) {
#ifdef XRT_OS_WINDOWS
		// The window client area, or the texture target's rect (ADR-060).
		if (!gl_client_geometry(c, &zones_target_w, &zones_target_h, NULL)) {
			zones_target_w = 0;
			zones_target_h = 0;
		}
#elif defined(__APPLE__)
		comp_gl_window_macos_get_dimensions(c->macos_window, &zones_target_w, &zones_target_h);
#endif
		if (zones_target_w == 0 || zones_target_h == 0) {
			zones_target_w = c->tile_columns * c->view_width;
			zones_target_h = c->tile_rows * c->view_height;
		}
	}

	glUseProgram(c->program_blit);
	glBindVertexArray(c->vao_empty);
	glDisable(GL_BLEND);

	GLint loc_tex = glGetUniformLocation(c->program_blit, "u_texture");
	GLint loc_rect = glGetUniformLocation(c->program_blit, "u_src_rect");
	// Ensure no Y-flip for atlas blit (u_flip_y may be stale from IOSurface blit)
	GLint loc_flip_atlas = glGetUniformLocation(c->program_blit, "u_flip_y");
	glUniform1f(loc_flip_atlas, 0.0f);

	// Uniform locations for the LAYERED (array) blit variant, used per-draw when
	// a swapchain has arraySize>1 (see the per-eye branch below).
	GLint loc_tex_arr = glGetUniformLocation(c->program_blit_array, "u_texture");
	GLint loc_rect_arr = glGetUniformLocation(c->program_blit_array, "u_src_rect");
	GLint loc_layer_arr = glGetUniformLocation(c->program_blit_array, "u_layer");
	GLint loc_flip_arr = glGetUniformLocation(c->program_blit_array, "u_flip_y");

	// OPAQUE_COVER's alpha-of-one, folded into the blit shaders' colour
	// scale/bias (#1621). Identity for every other mode.
	GLint loc_cscale = glGetUniformLocation(c->program_blit, "u_color_scale");
	GLint loc_cbias = glGetUniformLocation(c->program_blit, "u_color_bias");
	GLint loc_cscale_arr = glGetUniformLocation(c->program_blit_array, "u_color_scale");
	GLint loc_cbias_arr = glGetUniformLocation(c->program_blit_array, "u_color_bias");
	bool blit_color_folded = false;

	// Painter's-order state, ONE per tile (#1598/#1621). The FIRST layer into
	// a tile is a REPLACE whatever its flags say — the #225 compose-under
	// contract — and only later layers blend per their own flags. The shared
	// gate is comp_layer_tile_blend_mode().
	struct comp_layer_tile_state tiles[XRT_MAX_VIEWS] = {};

	/*
	 * #1580/#1581 — ONE camera per view per frame, shared by every layer
	 * type: the {pose, fov} `xrLocateViews` reported, in the compositor's
	 * ROOT layer space. The projection blit below is an identity-MVP
	 * fullscreen blit, so the view tile IS that frustum; a quad composed
	 * through any other camera lands on different display pixels than
	 * projection content at the same world pose. Resolved ONCE PER VIEW PER
	 * FRAME and hoisted out of the layer loop.
	 *
	 * The WHOLE DP eye set goes in, plus the frame's active view count, so
	 * branch (b) gets the state tracker's mono-collapse and per-view-eye
	 * rules; a left/right pair cannot express either. Canvas metres are 0
	 * (the GL leg does not wire its window metrics yet), which only limits
	 * branch (b) — every frame carrying a quad in the CTS composition set
	 * also carries a projection layer, so branch (a) fires.
	 *
	 * The return value is a DIAGNOSTIC, not "don't draw" — see the @warning
	 * on all three entry points in comp_layer_view_camera.h. `cameras[]` is
	 * ALWAYS fully populated, including on the legacy-placeholder branch (c),
	 * which returns false and logs once inside the helper. Gating a draw on
	 * it makes a fallback frame silently quad-less.
	 */
	uint32_t quad_view_count = c->eff_views > 0 ? c->eff_views : 1;
	if (quad_view_count > XRT_MAX_VIEWS) {
		quad_view_count = XRT_MAX_VIEWS;
	}
	bool any_camera_layer = false;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		// #1602: equirect2 is camera-framed too — its rays come from THIS
		// view's fov. A gate that still named only QUAD resolved nothing
		// for a frame carrying only an equirect2 background, and the draw
		// would have cast every ray through a zeroed camera.
		const enum xrt_layer_type t = c->layer_accum.layers[i].data.type;
		if (t == XRT_LAYER_QUAD || t == XRT_LAYER_EQUIRECT2) {
			any_camera_layer = true;
			break;
		}
	}
	struct comp_layer_view_camera cameras[XRT_MAX_VIEWS] = {};
	for (uint32_t view = 0; any_camera_layer && view < quad_view_count; view++) {
		(void)comp_layer_view_camera_select_eyes(&c->layer_accum, view,
		                                         c->have_cached_eye_pos ? &c->cached_eye_pos : NULL,
		                                         quad_view_count, NULL, 0.0f, 0.0f, &cameras[view]);
	}

	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		struct comp_layer *layer = &c->layer_accum.layers[i];

		/*
		 * #1581 — XrCompositionLayerQuad, composited IN SUBMISSION ORDER
		 * with the projection-class layers rather than in a later pass,
		 * because this loop already walks the accum in that order and each
		 * tile therefore sees every layer type in it. That is what the
		 * in-process D3D11 leg does (one loop, all types) and what the
		 * D3D12 port does, and it is the only way a projection layer
		 * submitted AFTER a quad can composite over it — which is exactly
		 * what the CTS ProjectionQuadProjection case submits. The separate
		 * later pass this replaces always drew quads on top, whatever the
		 * app asked for.
		 *
		 * The quad draw swaps program, viewport and scissor; the
		 * projection body below re-states its own program, viewport and
		 * blend per draw, so nothing has to be restored beyond the scissor
		 * (which gl_render_quad_layer disables on the way out).
		 */
		if (layer->data.type == XRT_LAYER_QUAD) {
			gl_render_quad_layer(c, layer, quad_view_count, cameras, tiles);
			continue;
		}

		/*
		 * #1602 — XR_KHR_composition_layer_equirect2, in the SAME
		 * submission-ordered loop and for the same reason: a projection
		 * layer submitted after an equirect2 background must composite
		 * over it, which is what a 360 backdrop with content in front of
		 * it is. The other Khronos layer type the CTS composition category
		 * turns on.
		 */
		if (layer->data.type == XRT_LAYER_EQUIRECT2) {
			gl_render_equirect2_layer(c, layer, quad_view_count, cameras, tiles);
			continue;
		}

		// #1544: cylinder, equirect1 and cube are accepted by the
		// compositor and still not drawn on this backend. Each needs its
		// own shader and its own uniform set, so they stay
		// accepted-but-undrawn until ported.

		// XR_DXR_display_zones: zone layers blit through the same pass at
		// a sub-tile viewport (alpha-over in layer-list order).
		const bool is_zone = layer->data.type == XRT_LAYER_ZONE_3D;
		if (layer->data.type != XRT_LAYER_PROJECTION &&
		    layer->data.type != XRT_LAYER_PROJECTION_DEPTH && !is_zone) {
			continue;
		}

		// CONTENT tile count from the SUBMISSION-derived effective layout
		// (#542) — no longer clamped by the hardware weave-state. Per-layer
		// view counts are still bounded by the frame's placement grid.
		uint32_t view_count = layer->data.view_count;
		if (view_count > c->eff_views) view_count = c->eff_views;
		if (view_count == 0) view_count = 1;

		/*
		 * Multi-screen M3: a routed frame paints each tile as a MOSAIC —
		 * every submitted view goes to its segment's tile, at that
		 * segment's rect inside it (comp_segments_route_place, the mapping
		 * the per-segment crop reads with), so cropping a segment out of
		 * every tile yields exactly its own views. The tile's blend mode is
		 * decided ONCE (#1598): every segment of a tile's first projection
		 * layer is that tile's base. Zones are never routed.
		 */
		const bool routed = seg_routed_frame && !is_zone;
		enum comp_layer_blend_mode routed_mode[XRT_MAX_VIEWS];
		uint32_t draw_count = view_count;
		if (routed) {
			const uint32_t route_tiles = c->eff_cols * c->eff_rows;
			for (uint32_t t = 0; t < route_tiles && t < XRT_MAX_VIEWS; t++) {
				routed_mode[t] = comp_layer_tile_blend_mode(&tiles[t], layer->data.flags);
			}
			draw_count = layer->data.view_count < XRT_MAX_VIEWS ? layer->data.view_count : XRT_MAX_VIEWS;
		}
		for (uint32_t eye = 0; eye < draw_count; eye++) {
			// The atlas tile this view lands in (its own, unrouted) and,
			// routed, the segment rect inside it (tile px, top-left).
			uint32_t tile_i = eye;
			struct comp_seg_rect route_rect = {0, 0, 0, 0};
			(void)route_rect; // read on Windows only (M3 routing)
			// How this draw composites (#1621), resolved BEFORE the draw
			// can bail out so "which layer is the tile's base" is a pure
			// function of the layer LIST, not of a transient swapchain
			// hiccup (D3D11 parity).
			//
			// A zone paints a SUB-RECT, so it is never a base cover and
			// keeps its own ADR-027 alpha-over rule verbatim — it marks the
			// tile (a projection layer after it blends over it) but
			// bypasses the first-layer gate.
			enum comp_layer_blend_mode mode;
			if (routed) {
#ifdef XRT_OS_WINDOWS
				struct comp_segments_route_slot slot;
				if (!comp_segments_route_place(&seg_route, layer->data.view_count,
					                       c->eff_cols * c->eff_rows, c->eff_tile_w, c->eff_tile_h,
					                       eye, &slot) ||
				    slot.tile >= XRT_MAX_VIEWS) {
					continue; // past every segment's routed range
				}
				tile_i = slot.tile;
				route_rect = slot.rect;
				mode = routed_mode[tile_i];
#else
				continue;
#endif
			} else if (eye < XRT_MAX_VIEWS && is_zone) {
				comp_layer_tile_mark_composited(&tiles[eye]);
				mode = (layer->data.flags & XRT_LAYER_COMPOSITION_UNPREMULTIPLIED_ALPHA_BIT) != 0
				           ? COMP_LAYER_BLEND_STRAIGHT
				           : COMP_LAYER_BLEND_PREMULTIPLIED;
			} else {
				mode = comp_layer_tile_blend_mode(eye < XRT_MAX_VIEWS ? &tiles[eye] : NULL,
				                                  layer->data.flags);
			}

			struct xrt_swapchain *sc = layer->sc_array[eye];
			if (sc == NULL) {
				continue;
			}

			struct comp_gl_swapchain *gsc = gl_swapchain(sc);
			uint32_t img_idx = layer->data.proj.v[eye].sub.image_index;
			if (img_idx >= gsc->image_count) {
				continue;
			}

			// Source rect from layer
			struct xrt_normalized_rect nr = layer->data.proj.v[eye].sub.norm_rect;
			if (nr.w <= 0.0f || nr.h <= 0.0f) {
				nr.x = 0.0f;
				nr.y = 0.0f;
				nr.w = 1.0f;
				nr.h = 1.0f;
			}

			// Set viewport for this eye in the atlas texture — tile-place
			// by the effective grid (#542). Mono content (views == 1)
			// gets one tile spanning the full content region; the DP
			// weaves or flattens per its own mode_3d.
			//
			// #1625: view 0 is the TOP-left tile AS DISPLAYED on every
			// backend. glViewport's Y origin is the BOTTOM, so the row
			// index has to be flipped here — u_tiling_view_origin_gl()
			// is that flip. Identity when eff_rows == 1.
			uint32_t tbx, tby, tbw, tbh; // per-view tile box
			{
				u_tiling_view_origin_gl(tile_i, c->eff_cols, c->eff_rows, c->eff_tile_w, c->eff_tile_h,
					                &tbx, &tby);
				tbw = c->eff_tile_w;
				tbh = c->eff_tile_h;
			}
			if (is_zone) {
				// XR_DXR_display_zones: scale the zone rect (client-
				// window px, top-left origin) into the tile box — in
				// zones frames the tile spans the full window, so
				// scale = tile/window. The atlas is a GL bottom-left
				// framebuffer, so the placement Y flips within the
				// tile (zone content stays GL-oriented, like a
				// projection tile). Premul vs straight alpha-over per
				// the UNPREMULTIPLIED flag (resolved above).
				if (zones_target_w == 0 || zones_target_h == 0) {
					continue;
				}
				const struct xrt_rect *zr = &layer->data.zone_3d.rect;
				const float zsx = (float)tbw / (float)zones_target_w;
				const float zsy = (float)tbh / (float)zones_target_h;
				GLint zx = (GLint)tbx + (GLint)((float)zr->offset.w * zsx);
				GLint zy = (GLint)tby +
				           (GLint)((float)((int32_t)zones_target_h - zr->offset.h - zr->extent.h) *
				                   zsy);
				GLsizei zw = (GLsizei)((float)zr->extent.w * zsx);
				GLsizei zh = (GLsizei)((float)zr->extent.h * zsy);
				if (zw <= 0 || zh <= 0) {
					continue;
				}
				gl_atlas_viewport(c, zx, zy, zw, zh);
			} else if (routed) {
#ifdef XRT_OS_WINDOWS
				// Multi-screen M3: the segment's rect inside the tile, in the
				// tile's GL (bottom-left) coordinates. The fullscreen triangle
				// is clipped to the viewport, so no scissor is needed.
				const struct comp_seg_rect g = comp_segments_gl_flip(&route_rect, tbh);
				gl_atlas_viewport(c, (GLint)tbx + g.x, (GLint)tby + g.y, (GLsizei)g.w, (GLsizei)g.h);
#endif
			} else {
				gl_atlas_viewport(c, tbx, tby, tbw, tbh);
			}

			// The shared blend state, plus the OPAQUE_COVER alpha-of-one
			// the fixed-function blender cannot produce.
			gl_apply_blend_mode(mode);
			float cscale[4] = {1.0f, 1.0f, 1.0f, 1.0f};
			float cbias[4] = {0.0f, 0.0f, 0.0f, 0.0f};
			comp_layer_blend_fold_opaque_cover(mode, cscale, cbias);
			blit_color_folded = blit_color_folded || mode == COMP_LAYER_BLEND_OPAQUE_COVER;

			// Honor the projection view's array layer (imageArrayIndex).
			// Layered swapchains sample the requested slice via the
			// sampler2DArray variant; single-layer swapchains keep the
			// sampler2D path. Program is selected per-draw (arrays are rare).
			const bool layered = gsc->target == GL_TEXTURE_2D_ARRAY;
			glActiveTexture(GL_TEXTURE0);
			if (layered) {
				uint32_t array_index = layer->data.proj.v[eye].sub.array_index;
				glUseProgram(c->program_blit_array);
				glUniform1f(loc_flip_arr, 0.0f);
				gl_bind_layer_source(GL_TEXTURE_2D_ARRAY, gsc->textures[img_idx], c->compose_active);
				glUniform1i(loc_tex_arr, 0);
				glUniform4f(loc_rect_arr, nr.x, nr.y, nr.w, nr.h);
				glUniform1f(loc_layer_arr, (float)array_index);
				glUniform4fv(loc_cscale_arr, 1, cscale);
				glUniform4fv(loc_cbias_arr, 1, cbias);
			} else {
				glUseProgram(c->program_blit);
				gl_bind_layer_source(GL_TEXTURE_2D, gsc->textures[img_idx], c->compose_active);
				glUniform1i(loc_tex, 0);
				glUniform4f(loc_rect, nr.x, nr.y, nr.w, nr.h);
				glUniform4fv(loc_cscale, 1, cscale);
				glUniform4fv(loc_cbias, 1, cbias);
			}

			// One-shot diagnostic: log blit params for both eyes
			{
				static int blit_log = 0;
				if (blit_log < 4) {
					U_LOG_W("GL BLIT eye=%u tex=%u img=%u nr=(%.3f,%.3f,%.3f,%.3f) "
					        "vp=(%u,%u,%u,%u) view_count=%u hw3d=%d",
					        eye, gsc->textures[img_idx], img_idx,
					        nr.x, nr.y, nr.w, nr.h,
					        tbx, tby, tbw, tbh,
					        view_count, c->hardware_display_3d);
					blit_log++;
				}
			}

			// Draw fullscreen quad (3 vertices, generated in vertex shader)
			glDrawArrays(GL_TRIANGLES, 0, 3);
		}
	}

	// Hand the pass back the way it was found: blending off, and the blit
	// programs' colour scale/bias back at identity for every other call site
	// (GL uniform state is per-program and persists — see
	// gl_seed_blit_color_identity).
	glDisable(GL_BLEND);
	if (blit_color_folded) {
		gl_seed_blit_color_identity(c->program_blit);
		gl_seed_blit_color_identity(c->program_blit_array);
	}

	// #1610: publish the composite BEFORE the capture below, so the
	// projection-only round trip photographs a correct atlas. A no-op on the
	// fast path, where the draws above already landed in the atlas.
	gl_publish_compose_to_atlas(c);

	// Projection-only capture point — atlas now contains projection-class
	// layers (projection, projection-depth, zone, quad) for every tile;
	// window-space layers haven't been rendered yet. Same boundary the D3D11
	// and D3D12 legs capture at (#1581 put the quad draw inside their layer
	// loops too), so the three backends photograph the same stage. Atlas is
	// bound as the FBO color attachment; the capture readback temporarily
	// attaches its own FBO and reads via glReadPixels (origin lower-left).
	gl_compositor_dispatch_capture(c, MCP_CAPTURE_MODE_PROJECTION_ONLY);

	// --- Step 1b: Render window-space layers (HUD overlays) ---
	// #1610: a composing frame pays for ONE more copy here, and only when a
	// window-space layer actually drew — the publish above already covered
	// the projection pass.
	bool window_space_drew = false;
	for (uint32_t i = 0; i < c->layer_accum.layer_count; i++) {
		struct comp_layer *layer = &c->layer_accum.layers[i];

		if (layer->data.type != XRT_LAYER_WINDOW_SPACE) {
			continue;
		}

		const struct xrt_layer_window_space_data *ws = &layer->data.window_space;
		struct xrt_swapchain *sc = layer->sc_array[0];
		if (sc == NULL) {
			continue;
		}

		struct comp_gl_swapchain *gsc = gl_swapchain(sc);
		uint32_t img_idx = ws->sub.image_index;
		if (img_idx >= gsc->image_count) {
			continue;
		}

		// Sub-image UV rect
		struct xrt_normalized_rect nr = ws->sub.norm_rect;
		if (nr.w <= 0.0f || nr.h <= 0.0f) {
			nr.x = 0.0f;
			nr.y = 0.0f;
			nr.w = 1.0f;
			nr.h = 1.0f;
		}

		glUseProgram(c->program_window_space);
		glEnable(GL_BLEND);
		// #1786: same rule as D3D11/D3D12/vk_native's window-space pass —
		// SOURCE_ALPHA_BIT clear means premultiplied bytes, set means
		// straight. Deliberately not comp_layer_blend_mode() (#1599).
		bool ws_premultiplied = (layer->data.flags & XRT_LAYER_COMPOSITION_BLEND_TEXTURE_SOURCE_ALPHA_BIT) == 0;
		glBlendFunc(ws_premultiplied ? GL_ONE : GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

		GLint loc_ws_rect = glGetUniformLocation(c->program_window_space, "u_rect");
		GLint loc_ws_tex = glGetUniformLocation(c->program_window_space, "u_texture");
		GLint loc_ws_src = glGetUniformLocation(c->program_window_space, "u_src_rect");

		// HUD tiles align with the projection tiles: same effective grid
		// (#542), independent of the hardware weave-state.
		uint32_t effective_views = c->eff_views > 0 ? c->eff_views : 1;
		for (uint32_t eye = 0; eye < effective_views; eye++) {
			// Set viewport for this eye in the effective grid — same
			// #1625 bottom-left-origin row flip as the projection and
			// quad passes, so the HUD lands in its view's tile.
			{
				uint32_t wsx = 0, wsy = 0;
				u_tiling_view_origin_gl(eye, c->eff_cols, c->eff_rows, c->eff_tile_w, c->eff_tile_h,
					                &wsx, &wsy);
				gl_atlas_viewport(c, (GLint)wsx, (GLint)wsy, c->eff_tile_w, c->eff_tile_h);
			}

			// Per-view disparity, graded across the view sweep (#413):
			// first view = -half, last = +half. Degenerates to the classic
			// -/+ pair for 2-view modes; a single view gets no shift.
			float half_disp = ws->disparity / 2.0f;
			float eye_shift = 0.0f;
			if (effective_views > 1) {
				float t = (float)eye / (float)(effective_views - 1);
				eye_shift = -half_disp + ws->disparity * t;
			}

			// Window-space fractional coords → NDC [-1, 1]
			float ndc_x = (ws->x + eye_shift) * 2.0f - 1.0f;
			float ndc_y = 1.0f - (ws->y + ws->height) * 2.0f; // flip Y: GL origin is bottom-left
			float ndc_w = ws->width * 2.0f;
			float ndc_h = ws->height * 2.0f;

			glUniform4f(loc_ws_rect, ndc_x, ndc_y, ndc_w, ndc_h);
			glUniform4f(loc_ws_src, nr.x, nr.y, nr.w, nr.h);
			glActiveTexture(GL_TEXTURE0);
			gl_bind_layer_source(GL_TEXTURE_2D, gsc->textures[img_idx], c->compose_active);
			glUniform1i(loc_ws_tex, 0);

			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
			window_space_drew = true;
		}

		glDisable(GL_BLEND);
	}

	// XR_DXR_cursor_depth v5 (ADR-046 Amendment 2 B): the runtime-drawn
	// cursor, LAST - over the projection, quad and window-space layers, never
	// occluded - and before the display processor. Into the same target the
	// pass painted, so the publish below (and the /tmp/dxr_atlas_trigger dump
	// after it) carries it. Not on a multi-screen routed frame (a tile is a
	// per-segment mosaic there).
	bool cursor_routed = false;
#ifdef XRT_OS_WINDOWS
	cursor_routed = seg_routed_frame;
#endif
	if (cursor_pending && cursor_routed) {
		u_cursor_draw_report_refused(&cursor_req, U_CURSOR_DRAW_REFUSAL_MULTI_SCREEN);
	}
	if (cursor_pending && !cursor_routed && gl_cursor_draw(c, &cursor_req, zones_target_w, zones_target_h)) {
		window_space_drew = true; // republish the compose target
	}

	// #1610: republish only if the window-space pass actually painted, then
	// hand the pass back with the encode OFF — everything downstream (the
	// Local2D flatten, the weave, the present blit) writes GL_RGBA8 targets
	// that already hold encoded bytes.
	if (window_space_drew) {
		gl_publish_compose_to_atlas(c);
	}
	glDisable(GL_FRAMEBUFFER_SRGB);
#ifdef XRT_GL_HUB
	if (c->atlas_top_down) {
		// Every later pass (and the native legs after a retire) is bottom-up.
		glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
	}
#endif

	} // end if (!zero_copy)

	// File-triggered atlas dump for autonomous screenshot verification.
	// `touch /tmp/dxr_atlas_trigger` and the next frame writes the composited
	// content region to /tmp/dxr_atlas.png. Mirrors the Windows D3D11-service
	// screenshot trigger pattern.
	//
	// #1628: this used to sit INSIDE the `if (!zero_copy)` block above, reading
	// whatever the atlas FBO happened to have bound. So the one path whose tile
	// placement could be wrong — zero-copy, which has no crop to re-place
	// anything — was also the one path that silently produced no PNG at all,
	// leaving the trigger file on disk looking like a broken capture. It now runs
	// on every frame and reads capture_src_texture via the shared readback, so a
	// zero-copy frame photographs the app's swapchain: the texture the DP is
	// actually handed. Deliberately keeps this dump's TRUE alpha
	// (force_opaque=false) — the MCP/atlas-capture callers stamp opaque per #425,
	// this one never did, and existing recipes read its alpha.
	{
		struct stat _st;
		if (stat("/tmp/dxr_atlas_trigger", &_st) == 0) {
		unlink("/tmp/dxr_atlas_trigger");
		if (!gl_compositor_capture_atlas_to_png(c, "/tmp/dxr_atlas.png",
			                                /*force_opaque=*/false)) {
			U_LOG_W("dxr_atlas_trigger: capture failed (zero_copy=%d src_tex=%u %ux%u)", (int)zero_copy,
				c->capture_src_texture, c->capture_src_width, c->capture_src_height);
		}
		}
	}

	// --- Step 2: Present atlas texture ---
	// Ensure VAO is bound for present draw calls (zero-copy skips the atlas
	// blit which normally binds it, causing GL_INVALID_OPERATION in core profile)
	glBindVertexArray(c->vao_empty);
	GLuint atlas_for_present = zero_copy ? zc_texture : c->atlas_texture;
#ifdef XRT_GL_HUB
	if (c->hub.active) {
		// #2317 P3: the hub weaves and presents; the GL weave, present,
		// DwmFlush pacing and repaint snapshot are not used.
		gl_hub_commit(c, &seg_content);
	} else if (c->hub.dp_owed) {
		gl_hub_hold_frame(c);
	} else
#endif
#ifdef XRT_OS_WINDOWS
	    if (c->has_shared_texture) {
		// Shared-texture present: weave into the dedicated GL render target
		// (shared_present_fbo → shared_gl_texture), then bridge the result into
		// the app's shared D3D surface via gl_shared_readback_upload
		// (glReadPixels → UpdateSubresource). The WGL_NV_DX_interop2 write-back
		// is bypassed — unreliable on this stack.
		glBindFramebuffer(GL_FRAMEBUFFER, c->shared_present_fbo);

		// Clear the whole render target to transparent first: in a zones frame
		// the composite/weave only paints the window sub-rect viewport, so the
		// surround must read through to the desktop (alpha 0) rather than show
		// stale pixels from a prior frame.
		glDisable(GL_SCISSOR_TEST);
		glViewport(0, 0, c->shared_width, c->shared_height);
		glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
		glClear(GL_COLOR_BUFFER_BIT);

		if (c->display_processor != NULL) {
			// DP target dims: canvas for texture apps; the full surface
			// otherwise.
			uint32_t dp_w = c->shared_width;
			uint32_t dp_h = c->shared_height;
			// ADR-060 (#2721): a bound session's canvas IS the target rect,
			// every frame (zones or not); one resolve feeds the canvas, the
			// windowless phase and the state reply.
			struct comp_texture_target_resolved tt_r = {};
			struct comp_texture_target tt_named = {};
			uint64_t tt_state = 0;
			bool tt_flat = false;
			const bool tt_ok =
			    gl_tt_bound(c) && gl_tt_before_weave(c, &tt_r, &tt_named, &tt_state, &tt_flat);
			if (tt_ok) {
				dp_w = tt_r.screen.w;
				dp_h = tt_r.screen.h;
			} else if (c->zones_frame) {
				// XR_DXR_display_zones: the zone PLACEMENT (layer_commit)
				// scales zone rects into the atlas tile by tile/window, so
				// the weave OUTPUT must be the window client dims too — NOT
				// the full shared surface. Mirrors the VK leg (dp_target =
				// settings.preferred = window dims) and the window-present
				// path.
				RECT zrc;
				if (c->hwnd != NULL && GetClientRect(c->hwnd, &zrc) &&
				    zrc.right > 0 && zrc.bottom > 0) {
					dp_w = (uint32_t)zrc.right;
					dp_h = (uint32_t)zrc.bottom;
				}
			}

			// Run the #439/#491/zones masked composite (transparency +
			// Local2D + zone wish) INTO the dedicated present FBO, exactly
			// like the window-present path. This is what makes the surround
			// see-through and composites the 2D zones — the plain weave is
			// opaque. Falls back to the plain weave when no composite is
			// needed (the helper returns false). Both land in
			// shared_present_fbo (distinct from the c->fbo the crop reuses).
			if (tt_flat) {
				gl_tt_flat(c, atlas_for_present, dp_w, dp_h); // ADR-060: off the 3D screen
			} else if (!gl_composite_local_2d(c, atlas_for_present, c->shared_present_fbo, dp_w, dp_h,
			                                  /*reuse_twod=*/false)) {
				gl_crop_and_process_dp(c, atlas_for_present, dp_w, dp_h, /*seg_split=*/false);
			}

			// Bridge the woven (dp_w×dp_h) region into the app's shared
			// texture. Re-bind the present FBO: the composite/crop bind their
			// own FBOs internally. (The zone-wish publish to the DP happens
			// once at the end of layer_commit via gl_sync_zone_mask_to_dp,
			// which consumes the zone_publish_tex this composite resolved.)
			glBindFramebuffer(GL_FRAMEBUFFER, c->shared_present_fbo);
			gl_shared_readback_upload(c, dp_w, dp_h);
			if (tt_ok) {
				// This tier does not segment a texture session: never SEGMENTED.
				gl_tt_store_state(c, tt_state, &tt_r, &tt_named);
			}
		} else {
			// No display processor: simple blit.
			glViewport(0, 0, c->shared_width, c->shared_height);
			glUseProgram(c->program_blit);
			glBindVertexArray(c->vao_empty);
			GLint loc_rect = glGetUniformLocation(c->program_blit, "u_src_rect");
			float sh_w = (c->atlas_tex_width > 0)
			    ? (float)(c->eff_cols * c->eff_tile_w) / (float)c->atlas_tex_width : 1.0f;
			float sh_h = (c->atlas_tex_height > 0)
			    ? (float)(c->eff_rows * c->eff_tile_h) / (float)c->atlas_tex_height : 1.0f;
			glUniform4f(loc_rect, 0.0f, 0.0f, sh_w, sh_h);
			GLint loc_flip = glGetUniformLocation(c->program_blit, "u_flip_y");
			glUniform1f(loc_flip, 0.0f);
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, atlas_for_present);
			GLint loc_out_tex = glGetUniformLocation(c->program_blit, "u_texture");
			glUniform1i(loc_out_tex, 0);
			glDrawArrays(GL_TRIANGLES, 0, 3);

			// Bridge the full surface into the app's shared texture.
			gl_shared_readback_upload(c, c->shared_width, c->shared_height);
		}

		glBindFramebuffer(GL_FRAMEBUFFER, 0);
	} else
#endif
#ifdef __APPLE__
	    if (c->has_shared_iosurface) {
		// Shared IOSurface mode: render into the IOSurface via its dedicated
		// FBO. Unlike the Windows D3D path, the GL→IOSurface write is direct
		// (the GL texture IS the IOSurface backing) — no readback bridge
		// needed. But the zones present must mirror the Windows leg otherwise:
		// dedicated FBO (the DP crop clobbers c->fbo), a transparent clear, the
		// window-dims zone weave, and the masked composite (for see-through +
		// Local2D). Content stays GL bottom-up; the app's blit must NOT flip Y.
		glBindFramebuffer(GL_FRAMEBUFFER, c->iosurface_present_fbo);

		// Clear the whole IOSurface to transparent first: in a zones frame the
		// composite/weave only paints the window sub-rect viewport, so the
		// surround must read through (alpha 0), not show stale pixels.
		glDisable(GL_SCISSOR_TEST);
		glViewport(0, 0, c->iosurface_width, c->iosurface_height);
		glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
		glClear(GL_COLOR_BUFFER_BIT);

		if (c->display_processor != NULL) {
			// DP target dims: canvas for texture apps; the full surface
			// otherwise.
			uint32_t dp_w = c->iosurface_width;
			uint32_t dp_h = c->iosurface_height;
			if (c->zones_frame) {
				// XR_DXR_display_zones: the zone PLACEMENT (layer_commit)
				// scales zone rects into the atlas tile by tile/window, so
				// the weave OUTPUT must be the window client dims too — NOT
				// the full IOSurface. Parity with the Windows shared path.
				uint32_t win_w = 0, win_h = 0;
				comp_gl_window_macos_get_dimensions(c->macos_window, &win_w, &win_h);
				if (win_w > 0 && win_h > 0) {
					dp_w = win_w;
					dp_h = win_h;
				}
			}

			// Run the #439/#491/zones masked composite (transparency +
			// Local2D + zone wish) INTO the dedicated IOSurface FBO, exactly
			// like the window-present path. Falls back to the plain weave when
			// no composite is needed (the helper returns false). The zone-wish
			// publish to the DP happens once at end of layer_commit via
			// gl_sync_zone_mask_to_dp, which consumes the resolved wish.
			if (!gl_composite_local_2d(c, atlas_for_present, c->iosurface_present_fbo, dp_w, dp_h, /*reuse_twod=*/false)) {
				gl_crop_and_process_dp(c, atlas_for_present, dp_w, dp_h, /*seg_split=*/false);
			}
		} else {
			// No display processor: simple blit, no Y-flip.
			glViewport(0, 0, c->iosurface_width, c->iosurface_height);
			glUseProgram(c->program_blit);
			glBindVertexArray(c->vao_empty);
			GLint loc_rect = glGetUniformLocation(c->program_blit, "u_src_rect");
			float used_w = (c->atlas_tex_width > 0)
			    ? (float)(c->eff_cols * c->eff_tile_w) / (float)c->atlas_tex_width : 1.0f;
			float used_h = (c->atlas_tex_height > 0)
			    ? (float)(c->eff_rows * c->eff_tile_h) / (float)c->atlas_tex_height : 1.0f;
			glUniform4f(loc_rect, 0.0f, 0.0f, used_w, used_h);
			GLint loc_flip = glGetUniformLocation(c->program_blit, "u_flip_y");
			glUniform1f(loc_flip, 0.0f);
			glActiveTexture(GL_TEXTURE0);
			glBindTexture(GL_TEXTURE_2D, atlas_for_present);
			GLint loc_out_tex = glGetUniformLocation(c->program_blit, "u_texture");
			glUniform1i(loc_out_tex, 0);
			glDrawArrays(GL_TRIANGLES, 0, 3);
		}

		glFlush();

		glBindFramebuffer(GL_FRAMEBUFFER, 0);
	} else
#endif
	{
		// #868: publish what the repaint thread replays. Armed only off the
		// zero-copy path — there the atlas IS the app's own texture, which it
		// redraws, so replaying it would weave whatever the app has since drawn.
		c->repaint.atlas_tex = atlas_for_present;
		c->repaint.seg_content = seg_content;
		c->repaint.armed = !zero_copy;
		// The HUD's dt is the APP's frame delta; a repaint reports the last
		// real frame's, not a repaint-to-repaint interval.
		c->repaint.last_dt = dt;

		gl_window_present(c, atlas_for_present, dt, /*is_repaint=*/false);

		/*
		 * #885 diag probe (DXR_WEAVE_REPAINT_APPTHREAD=1): run the EXACT repaint
		 * replay — same is_repaint=true path, same reuse_twod semantics — but on
		 * the APP thread, immediately after the real present. Discriminates
		 * "the replay path is broken" from "the DP is thread-affine": if this
		 * replay weaves zone B + background correctly while the repaint-thread
		 * one blacks them out, the difference is the THREAD, not the path.
		 * Diagnostic only; never a default (double weave per frame).
		 */
		{
			static int app_replay = -1;
			if (app_replay < 0) {
				const char *e = getenv("DXR_WEAVE_REPAINT_APPTHREAD");
				app_replay = (e != NULL && e[0] == '1') ? 1 : 0;
			}
			if (app_replay == 1 && !zero_copy) {
				gl_window_present(c, atlas_for_present, dt, /*is_repaint=*/true);
			}
		}

		// Only a REAL frame resets the quiet-gate (ADR-062: a frame skipped
		// while hidden is not one, so the first repaint tick after the window
		// is seen again re-weaves at once).
#ifdef XRT_OS_WINDOWS
		if (!c->t2.hidden)
#endif
		{
			c->repaint.last_app_frame_ns = os_monotonic_get_ns();
			u_repaint_gate_on_app_frame(&c->repaint.gate, c->repaint.last_app_frame_ns);
		}
	}

	// Cache eye positions AFTER process_atlas (which updates the SR weaver's
	// eye tracker). xrLocateViews calls get_predicted_eye_positions BEFORE
	// layer_commit, so it needs cached data from the previous frame.
	if (c->display_processor != NULL) {
		struct xrt_eye_positions fresh_eyes = {0};
		bool fresh_ok = xrt_display_processor_gl_get_predicted_eye_positions(
		        c->display_processor, &fresh_eyes);
		static int cache_log = 0;
		if (cache_log < 5) {
			U_LOG_W("EYE-CACHE[%d]: ok=%d valid=%d count=%d "
			        "e0=(%.4f,%.4f,%.4f) e1=(%.4f,%.4f,%.4f)",
			        cache_log, fresh_ok, fresh_eyes.valid, fresh_eyes.count,
			        fresh_eyes.eyes[0].x, fresh_eyes.eyes[0].y, fresh_eyes.eyes[0].z,
			        fresh_eyes.eyes[1].x, fresh_eyes.eyes[1].y, fresh_eyes.eyes[1].z);
			cache_log++;
		}
		if (fresh_ok && fresh_eyes.valid) {
			c->cached_eye_pos = fresh_eyes;
			c->have_cached_eye_pos = true;
			// N6 Part 1 (#2144): the per-frame answer feeds the ring, keyed
			// by the time it was asked.
			u_eye_history_push(&c->eye_hist, &fresh_eyes, (int64_t)os_monotonic_get_ns());
		}
	}
#ifdef XRT_GL_HUB
	else if (c->hub.active) {
		// #2317 P3: the weaver this frame was the hub's D3D11 one.
		struct xrt_eye_positions fresh_eyes = {0};
		if (comp_hub_d3d11_get_predicted_eye_positions(c->hub.split, &fresh_eyes) && fresh_eyes.valid) {
			c->cached_eye_pos = fresh_eyes;
			c->have_cached_eye_pos = true;
			u_eye_history_push(&c->eye_hist, &fresh_eyes, (int64_t)os_monotonic_get_ns());
		}
	}
#endif

	glBindVertexArray(0);
	glUseProgram(0);
	glBindTexture(GL_TEXTURE_2D, 0);

	// Restore previous GL state
	if (prev_depth_test) glEnable(GL_DEPTH_TEST);
	if (prev_blend) glEnable(GL_BLEND);
	if (prev_cull_face) glEnable(GL_CULL_FACE);
	if (prev_scissor_test) glEnable(GL_SCISSOR_TEST);

	// #224 / ADR-027 P4: sideband-sync this client's zone state with the DP
	// while our GL context is still current (the DP samples the texture
	// during the call) — in zones frames this publishes the WISH the
	// composite just resolved; in legacy frames the sticky submitted mask;
	// the clear edge otherwise.
	gl_sync_zone_mask_to_dp(c);

	// Post-compose capture (#210) — runs while our GL context is still
	// current so glReadPixels from atlas_texture is valid. Skipped if the
	// intent was projection-only (consumed earlier) or empty.
	gl_compositor_dispatch_capture(c, MCP_CAPTURE_MODE_POST_COMPOSE);

	// Restore previous GL context (critical for shared texture mode where
	// app has its own context and needs it back after compositor work)
#ifdef XRT_OS_WINDOWS
	gl_restore_caller_context("layer_commit", prev_hdc, prev_hglrc);
#elif defined(__APPLE__)
	if (prev_cgl_ctx != NULL) {
		CGLSetCurrentContext(prev_cgl_ctx);
	}
#endif

	return XRT_SUCCESS;
}

/*!
 * #868 locking wrapper. Serialises the whole frame path against the repaint
 * replay, so the GL context, the vendor weave and the present are never
 * concurrent with a repaint's.
 *
 * app_frame_in_progress is cleared here — under the lock, after the frame path
 * returns — and unconditionally, so an early return inside cannot leak it and
 * wedge the repaint loop off permanently.
 */
static xrt_result_t
gl_compositor_layer_commit(struct xrt_compositor *xc, xrt_graphics_sync_handle_t sync_handle)
{
	struct comp_gl_compositor *c = gl_comp(xc);

	os_mutex_lock(&c->mutex);
	xrt_result_t xret = gl_compositor_layer_commit_locked(xc, sync_handle);
	c->repaint.app_frame_in_progress = false;
	os_mutex_unlock(&c->mutex);

	return xret;
}


/*
 *
 * Compositor destroy
 *
 */

static void
gl_compositor_destroy(struct xrt_compositor *xc)
{
	struct comp_gl_compositor *c = gl_comp(xc);

#ifdef XRT_OS_WINDOWS
	// #2671: join the visibility tracker before anything its callback touches
	// (the hub, the DP, dp_swap_mutex). No lock is held here, so the join
	// cannot wait on one. Freed last: the segment manager and the hub borrow it.
	u_window_visibility_stop(c->visibility);
#elif defined(__APPLE__)
	// #2671: join the tracker before anything its callback touches (the DP,
	// dp_swap_mutex). It retains its view, so the window teardown below is safe.
	u_window_visibility_stop(c->visibility);
#endif

	// #868: stop the repaint loop FIRST — it holds the GL context and touches
	// the display processor, both torn down below.
	os_thread_helper_destroy(&c->repaint_thread);
	os_mutex_destroy(&c->mutex);
	os_mutex_destroy(&c->cursor_measure_mutex);

	mcp_capture_uninstall();
	mcp_capture_fini(&c->mcp_capture);

	/*
	 * #1522: SAVE the caller's GL context before claiming ours.
	 *
	 * Every other entry point that makes the compositor context current
	 * saves and restores the caller's — create_swapchain, layer_commit
	 * ("critical … app has its own context and needs it back"), and
	 * comp_gl_compositor_create. This one did not: it claimed the
	 * compositor context and ended with an unconditional
	 * wglMakeCurrent(NULL, NULL), so xrDestroySession returned to the app
	 * with NOTHING current on its thread. Every GL call the app then made
	 * before its own next make-current went through a GLAD ICD entry point
	 * with a null current context — an access violation inside the ICD, at
	 * whatever call site happened to come first. Under the CTS's
	 * session churn that reads as a nondeterministic teardown SIGSEGV with
	 * no DisplayXR frame on the stack.
	 *
	 * Restored at the end of the platform block below, AFTER our own
	 * context is deleted (deleting a context that is current on this thread
	 * is undefined).
	 */
#ifdef XRT_OS_WINDOWS
	HDC prev_hdc = wglGetCurrentDC();
	HGLRC prev_hglrc = wglGetCurrentContext();

	// Make compositor context current for GL resource cleanup
	if (c->hglrc) {
		(void)gl_make_current_checked("destroy", c->hdc, c->hglrc);
	}
#elif defined(__APPLE__)
	CGLContextObj prev_cgl_ctx = CGLGetCurrentContext();

	// Same rule on the macOS leg: the glDelete* calls below belong on the
	// compositor's context, not on whatever the app left current.
	if (c->macos_window != NULL) {
		comp_gl_window_macos_make_current(c->macos_window);
	}
#endif

	// #224 P4: withdraw this client's zone contribution from the vendor's
	// union before the DP goes away (clear-on-teardown edge; the
	// compositor's GL context was made current above).
	if (c->zone_published && c->display_processor != NULL) {
		xrt_display_processor_gl_clear_local_zone_mask(c->display_processor);
		c->zone_published = false;
	}
#ifdef XRT_OS_WINDOWS
	// #2405: detach the drag snap before any DP dies (the setter waits out a
	// snap in flight).
	if (c->owns_window && c->own_window != NULL) {
		comp_d3d11_window_set_snap_provider(c->own_window, NULL, NULL);
	}
	// #2725: same for the texture target's reference-window snap.
	comp_tt_drag_snap_destroy(&c->tt.drag_snap);
	// Multi-screen M6: the segment DPs (and their GL objects) go first, on
	// this context. No hooks: the primary DP is destroyed right below, so the
	// window is not handed back to it.
	comp_gl_segments_set_hwnd_hooks(c->segments, NULL);
	comp_gl_segments_destroy(&c->segments);
	free(c->seg_screens);
	c->seg_screens = NULL;
	free(c->seg_sys_info);
	c->seg_sys_info = NULL;
	os_mutex_destroy(&c->seg_pub_mutex);
#endif
#ifdef XRT_GL_HUB
	// #2317 P3: the hub (its bridge quiesced inside), then the deposit (GL
	// objects first, on this context), then the GL atlas is ours again.
	// (A capture intent still stashed for it dies with the MCP box above.)
	c->hub.capture.pending = false;
	comp_hub_d3d11_destroy(&c->hub.split);
	if (c->hub.dep != NULL) {
		comp_gl_deposit_destroy(&c->hub.dep);
		c->atlas_texture = c->hub.native_atlas;
	}
	c->hub.active = false;
#endif
	xrt_display_processor_gl_destroy(&c->display_processor);
	os_mutex_destroy(&c->dp_swap_mutex);
#ifdef XRT_OS_WINDOWS
	os_mutex_destroy(&c->tt.mutex);
#endif
	u_eye_history_destroy(&c->eye_hist); // N6 Part 1 (#2144)

	// Destroy HUD
	if (c->hud_texture) glDeleteTextures(1, &c->hud_texture);
	u_hud_destroy(&c->hud);

	if (c->dp_input_texture) glDeleteTextures(1, &c->dp_input_texture);
	if (c->dp_crop_fbo) glDeleteFramebuffers(1, &c->dp_crop_fbo);
	if (c->program_blit) glDeleteProgram(c->program_blit);
	if (c->program_blit_array) glDeleteProgram(c->program_blit_array);
	if (c->program_window_space) glDeleteProgram(c->program_window_space);
	// XR_DXR_cursor_depth v5 draw resources (zero unless ever requested).
	if (c->cursor_draw.program)
		glDeleteProgram(c->cursor_draw.program);
	if (c->cursor_draw.program_soft)
		glDeleteProgram(c->cursor_draw.program_soft);
	if (c->cursor_draw.default_tex)
		glDeleteTextures(1, &c->cursor_draw.default_tex);
	comp_cursor_look_fini(&c->cursor_draw.look);
	// XR_DXR_cursor_depth v7 copy resources (zero unless ever requested).
	for (uint32_t s = 0; s < 3; s++) {
		if (c->cursor_measure.fence[s] != NULL) {
			glDeleteSync(c->cursor_measure.fence[s]);
		}
		if (c->cursor_measure.pbo[s]) {
			glDeleteBuffers(1, &c->cursor_measure.pbo[s]);
		}
	}
	if (c->cursor_measure.fbo) {
		glDeleteFramebuffers(1, &c->cursor_measure.fbo);
	}
	if (c->program_masked_composite) glDeleteProgram(c->program_masked_composite);
	if (c->program_quad) glDeleteProgram(c->program_quad);
	if (c->program_quad_array) glDeleteProgram(c->program_quad_array);
	if (c->program_equirect2)
		glDeleteProgram(c->program_equirect2);
	if (c->program_equirect2_array)
		glDeleteProgram(c->program_equirect2_array);
	if (c->vao_empty) glDeleteVertexArrays(1, &c->vao_empty);
	if (c->fbo) glDeleteFramebuffers(1, &c->fbo);
	if (c->atlas_texture) glDeleteTextures(1, &c->atlas_texture);
	if (c->compose_texture) glDeleteTextures(1, &c->compose_texture); // #1610 private compose target
	// #439 Phase 3 — Local2D composite scratch.
	if (c->weave_tex) glDeleteTextures(1, &c->weave_tex);
	if (c->weave_fbo) glDeleteFramebuffers(1, &c->weave_fbo);
	if (c->local2d_scratch_tex) glDeleteTextures(1, &c->local2d_scratch_tex);
	if (c->local2d_scratch_fbo) glDeleteFramebuffers(1, &c->local2d_scratch_fbo);
	if (c->implicit_mask_tex) glDeleteTextures(1, &c->implicit_mask_tex);
	if (c->implicit_mask_fbo) glDeleteFramebuffers(1, &c->implicit_mask_fbo);
	if (c->feather_mask_tex) glDeleteTextures(1, &c->feather_mask_tex);
	if (c->feather_mask_fbo) glDeleteFramebuffers(1, &c->feather_mask_fbo);
	// #491 part 3 — 2D-under backdrop scratch.
	if (c->backdrop_scratch_tex) glDeleteTextures(1, &c->backdrop_scratch_tex);
	if (c->backdrop_scratch_fbo) glDeleteFramebuffers(1, &c->backdrop_scratch_fbo);
	// #1795 — private linear-blend Local2D flatten target.
	if (c->local2d_linear_tex) glDeleteTextures(1, &c->local2d_linear_tex);
	if (c->local2d_linear_fbo) glDeleteFramebuffers(1, &c->local2d_linear_fbo);

#ifdef XRT_OS_WINDOWS
	// Clean up D3D11 shared-texture present resources (readback bridge; no interop).
	if (c->has_shared_texture) {
		if (c->shared_present_fbo) {
			glDeleteFramebuffers(1, &c->shared_present_fbo);
		}
		if (c->shared_gl_texture) {
			glDeleteTextures(1, &c->shared_gl_texture);
		}
		if (c->shared_readback_cpu) {
			free(c->shared_readback_cpu);
			c->shared_readback_cpu = NULL;
			c->shared_readback_cap = 0;
		}
		if (c->dx_shared_texture) {
			c->dx_shared_texture->Release();
		}
		if (c->dx_context) {
			c->dx_context->Release();
		}
		if (c->dx_device) {
			c->dx_device->Release();
		}
	}

	// Tear down the transparent DComp present path (no-op if !dcomp_active).
	// Runs while the GL context is still current (it deletes GL tex/FBO).
	gl_destroy_dcomp_present(c);

	if (c->hglrc) {
		/*
		 * The app never runs on the compositor context, so this cannot
		 * fire — but restoring a context we just deleted would be worse
		 * than leaving none current, so drop the restore if it does.
		 */
		if (prev_hglrc == c->hglrc) {
			prev_hglrc = NULL;
		}
		wglMakeCurrent(NULL, NULL);
		wglDeleteContext(c->hglrc);
		c->hglrc = NULL;
	}

	/*
	 * #1522: hand the app back exactly what it had. A caller that genuinely
	 * had nothing current keeps nothing current.
	 */
	if (prev_hglrc != NULL) {
		gl_restore_caller_context("destroy", prev_hdc, prev_hglrc);
	}

	/*
	 * #1522: hand the common (cache) DC back. GetDC() borrowed it from a
	 * bounded process-wide cache — neither the shared window module's class
	 * nor an app's is CS_OWNDC — and nothing released it, so every GL session
	 * leaked one for the life of the process. Must run while c->hwnd is still
	 * valid, i.e. before the window destroy below, and after the context that
	 * used it is gone. Harmless (returns 1) if the app's class happens to
	 * carry CS_OWNDC.
	 */
	if (c->hdc != NULL) {
		if (c->hwnd != NULL) {
			ReleaseDC(c->hwnd, c->hdc);
		}
		c->hdc = NULL;
	}

	if (c->owns_window && c->own_window != NULL) {
		comp_d3d11_window_destroy(&c->own_window);
	} else if (c->owns_window && c->hwnd) {
		DestroyWindow(c->hwnd);
	}
#elif defined(__APPLE__)
	if (c->iosurface_present_fbo) {
		glDeleteFramebuffers(1, &c->iosurface_present_fbo);
	}
	if (c->iosurface_gl_texture) {
		glDeleteTextures(1, &c->iosurface_gl_texture);
	}

	/*
	 * #1522: restore BEFORE the window (and with it the compositor's
	 * NSOpenGLContext) goes away, so the app's context is current again and
	 * nothing is left pointing at a destroyed one.
	 */
	CGLSetCurrentContext(prev_cgl_ctx);

	if (c->macos_window != NULL) {
		comp_gl_window_macos_destroy(&c->macos_window);
	}
#endif

#if defined(XRT_OS_WINDOWS) || defined(__APPLE__)
	u_window_visibility_destroy(&c->visibility); // #2671: borrowed by nothing now
#endif
	free(c);
}


/*
 *
 * Supported formats
 *
 */

static void
gl_compositor_set_formats(struct comp_gl_compositor *c)
{
	// GL format enum values. Depth formats are advertised so apps that require
	// a depth swapchain (Godot's OpenXR module fails to initialise without one)
	// can create it; depth is not composed (no XR_KHR_composition_layer_depth).
	c->base.base.info.format_count = 9;
	c->base.base.info.formats[0] = 0x8058; // GL_RGBA8
	c->base.base.info.formats[1] = 0x8C43; // GL_SRGB8_ALPHA8
	c->base.base.info.formats[2] = 0x881A; // GL_RGBA16F
	c->base.base.info.formats[3] = 0x8814; // GL_RGBA32F
	c->base.base.info.formats[4] = 0x8CAC; // GL_DEPTH_COMPONENT32F
	c->base.base.info.formats[5] = 0x88F0; // GL_DEPTH24_STENCIL8
	c->base.base.info.formats[6] = 0x81A6; // GL_DEPTH_COMPONENT24
	c->base.base.info.formats[7] = 0x81A5; // GL_DEPTH_COMPONENT16
	c->base.base.info.formats[8] = 0x8CAD; // GL_DEPTH32F_STENCIL8 (#2447)
}


/*
 *
 * Platform-specific window/context creation
 *
 */

#ifdef XRT_OS_WINDOWS

//! GLAD loader: try wglGetProcAddress first, fall back to GetProcAddress on opengl32.dll.
static GLADapiproc
gl_get_proc_addr(void *userptr, const char *name)
{
	GLADapiproc ret = (GLADapiproc)wglGetProcAddress(name);
	if (ret == NULL) {
		ret = (GLADapiproc)GetProcAddress((HMODULE)userptr, name);
	}
	return ret;
}

static bool
gl_create_window_and_context(struct comp_gl_compositor *c,
                              void *window_handle,
                              void *app_gl_context,
                              uint32_t width,
                              uint32_t height,
                              int32_t screen_left,
                              int32_t screen_top)
{
	/*
	 * #1522: no window class is registered here any more. This function used
	 * to register a private CS_OWNDC class "DisplayXRGLCompositor" with its
	 * own window proc, but nothing ever created a window from it — the
	 * self-owned window comes from comp_d3d11_window_create() below, and an
	 * app-supplied HWND is the app's own class. The registration was dead
	 * from the day the GL leg moved to the shared window module, and it
	 * leaked one process-global class atom per GL session.
	 */
	if (window_handle != NULL) {
		c->hwnd = (HWND)window_handle;
		c->owns_window = false;
	} else {
		// Use shared window module — borderless fullscreen on Leia display,
		// dedicated thread with message pump, QWERTY input support.
		uint32_t win_w = width > 0 ? width : GL_DEFAULT_WIDTH;
		uint32_t win_h = height > 0 ? height : GL_DEFAULT_HEIGHT;
		xrt_result_t xret = comp_d3d11_window_create(
		    win_w, win_h, screen_left, screen_top, &c->own_window);
		if (xret != XRT_SUCCESS) {
			U_LOG_E("Failed to create self-owned window for GL compositor");
			return false;
		}
		c->hwnd = (HWND)comp_d3d11_window_get_hwnd(c->own_window);
		c->owns_window = true;
	}

	if (c->hwnd == NULL) {
		U_LOG_E("Failed to get window handle");
		return false;
	}

	/*
	 * #1522: a COMMON (cache) device context — neither the shared window
	 * module's class nor an app's is CS_OWNDC, so this handle is on loan from
	 * a bounded process-wide cache and MUST be handed back with ReleaseDC.
	 * gl_compositor_destroy() does that, while c->hwnd is still alive.
	 */
	c->hdc = GetDC(c->hwnd);

	// Set pixel format
	PIXELFORMATDESCRIPTOR pfd = {0};
	pfd.nSize = sizeof(pfd);
	pfd.nVersion = 1;
	pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
	pfd.iPixelType = PFD_TYPE_RGBA;
	pfd.cColorBits = 32;
	pfd.cDepthBits = 24;
	int pf = ChoosePixelFormat(c->hdc, &pfd);
	SetPixelFormat(c->hdc, pf, &pfd);

	// Create GL context (sharing with app context if provided)
	c->app_hglrc = (HGLRC)app_gl_context;
	c->hglrc = wglCreateContext(c->hdc);
	if (c->hglrc == NULL) {
		U_LOG_E("Failed to create WGL context");
		return false;
	}

	// Share texture namespace with app context
	if (c->app_hglrc != NULL) {
		if (!wglShareLists(c->app_hglrc, c->hglrc)) {
			U_LOG_E("wglShareLists failed: %lu", GetLastError());
			return false;
		}
	}

	(void)gl_make_current_checked("create", c->hdc, c->hglrc);

	// Load GL and WGL function pointers via GLAD
	HMODULE opengl_dll = LoadLibraryW(L"opengl32.dll");
	if (opengl_dll == NULL) {
		U_LOG_E("Failed to load opengl32.dll");
		return false;
	}

	int wgl_result = gladLoadWGLUserPtr(c->hdc, gl_get_proc_addr, opengl_dll);
	int gl_result = gladLoadGLUserPtr(gl_get_proc_addr, opengl_dll);

	if (wgl_result == 0 || gl_result == 0) {
		U_LOG_E("Failed to load GLAD functions: WGL=%d, GL=%d", wgl_result, gl_result);
		FreeLibrary(opengl_dll);
		return false;
	}

	U_LOG_W("GLAD loaded: GL %d.%d, renderer: %s",
	         GLAD_VERSION_MAJOR(gl_result), GLAD_VERSION_MINOR(gl_result),
	         glGetString ? (const char *)glGetString(GL_RENDERER) : "unknown");

	// #1159: latch the GL context's adapter (when the driver reports it) and
	// state, once per session, that GL placement is OS-advisory (ADR-037 §5).
	// Must be here: the context is current and GLAD is loaded, and it runs for
	// EVERY GL session, including ones that create no interop device at all —
	// the limitation is a property of the session, not of the bridge.
	gl_log_placement_advisory_once(c, screen_left, screen_top);

	return true;
}
#endif // XRT_OS_WINDOWS


/*
 *
 * GL resource initialization
 *
 */

static bool
gl_init_resources(struct comp_gl_compositor *c, uint32_t width, uint32_t height)
{
	// Initialize tile layout from active rendering mode if available
	if (c->xdev != NULL && c->xdev->hmd != NULL) {
		uint32_t idx = c->xdev->hmd->active_rendering_mode_index;
		if (idx < c->xdev->rendering_mode_count &&
		    c->xdev->rendering_modes[idx].tile_columns > 0) {
			c->tile_columns = c->xdev->rendering_modes[idx].tile_columns;
			c->tile_rows = c->xdev->rendering_modes[idx].tile_rows;
		}
	}
	// Default to 2x1 (stereo) if not set
	if (c->tile_columns == 0) {
		c->tile_columns = 2;
		c->tile_rows = 1;
	}

	c->view_width = width / c->tile_columns;
	c->view_height = height / c->tile_rows;

	// Compile shaders
	c->program_blit = create_program(VS_FULLSCREEN_QUAD, FS_BLIT);
	c->program_blit_array = create_program(VS_FULLSCREEN_QUAD, FS_BLIT_ARRAY);
	c->program_window_space = create_program(VS_WINDOW_SPACE, FS_TEXTURED);
	// #439 Phase 3 — masked 2D-over-3D composite (flatten reuses program_window_space).
	c->program_masked_composite = create_program(VS_FULLSCREEN_QUAD, FS_MASKED_COMPOSITE);
	// #1581 — XrCompositionLayerQuad.
	c->program_quad = create_program(VS_QUAD, FS_QUAD);
	c->program_quad_array = create_program(VS_QUAD, FS_QUAD_ARRAY);
	// #1602 — XR_KHR_composition_layer_equirect2. One shared math body, two
	// sampler preambles; see compile_shader_parts().
	c->program_equirect2 = create_program_parts(VS_EQUIRECT2, FS_EQUIRECT2_PREAMBLE, FS_EQUIRECT2_BODY);
	c->program_equirect2_array = create_program_parts(VS_EQUIRECT2, FS_EQUIRECT2_ARRAY_PREAMBLE, FS_EQUIRECT2_BODY);

	if (!c->program_blit || !c->program_blit_array || !c->program_window_space || !c->program_masked_composite ||
	    !c->program_quad || !c->program_quad_array || !c->program_equirect2 || !c->program_equirect2_array) {
		U_LOG_E("Failed to compile GL compositor shaders");
		return false;
	}

	// Seed the blit programs' colour scale/bias to IDENTITY (#1621). GL
	// uniforms default to zero, and a zero scale is BLACK — so the default
	// has to be written once, here, rather than relied upon. Only the atlas
	// projection loop ever changes it (to fold an OPAQUE_COVER alpha-of-one),
	// and it restores identity when it is done; every other blit call site
	// therefore never touches these two.
	gl_seed_blit_color_identity(c->program_blit);
	gl_seed_blit_color_identity(c->program_blit_array);

	// Empty VAO for vertex-shader-generated geometry
	glGenVertexArrays(1, &c->vao_empty);

	// FBO for offscreen rendering into atlas texture
	glGenFramebuffers(1, &c->fbo);

	// FBO for cropping atlas to content dims before DP
	glGenFramebuffers(1, &c->dp_crop_fbo);

	// Atlas texture — always worst-case sized across all rendering modes.
	// Per-frame content region may be smaller; compositor crops before DP.
	uint32_t atlas_width = c->tile_columns * c->view_width;
	uint32_t atlas_height = c->tile_rows * c->view_height;
	if (c->xdev != NULL && c->xdev->rendering_mode_count > 0) {
		u_tiling_compute_system_atlas(c->xdev->rendering_modes,
		                              u_device_rendering_modes_envelope_count(c->xdev), &atlas_width,
		                              &atlas_height);
	}
	c->atlas_tex_width = atlas_width;
	c->atlas_tex_height = atlas_height;
	glGenTextures(1, &c->atlas_texture);
	glBindTexture(GL_TEXTURE_2D, c->atlas_texture);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
	             atlas_width, atlas_height, 0,
	             GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glBindTexture(GL_TEXTURE_2D, 0);

	c->hardware_display_3d = true;
#if defined(XRT_OS_WINDOWS) || defined(__APPLE__)
	c->session_wants_3d = true; // #2671: what a hidden window's return restores
#endif

	// #1610: resolve the one post-4.1 entry point the compose path needs,
	// once, with the context current. A no-op where GLAD already did it.
	gl_load_post_41_entry_points();

	// #1589/#1610 — latch the escape hatch once and state the regime once.
	// That WARN is the only evidence a capture has for which colour regime
	// produced it, so it is logged either way, not only when the hatch is on.
	c->legacy_color = u_color_legacy_unorm_encoded();
	u_color_log_state_once("gl");

	U_LOG_W("GL compositor resources initialized: %ux%u per eye, atlas %ux%u (%u cols x %u rows)",
	         c->view_width, c->view_height, atlas_width, atlas_height, c->tile_columns, c->tile_rows);

	return true;
}


/*
 *
 * Public API
 *
 */

void
comp_gl_compositor_set_system_devices(struct xrt_compositor *xc, struct xrt_system_devices *xsysd)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	c->xsysd = xsysd;
#ifdef XRT_OS_WINDOWS
	if (c->own_window != NULL) {
		comp_d3d11_window_set_system_devices(c->own_window, xsysd);
	}
#endif
}

void
comp_gl_compositor_set_sys_info(struct xrt_compositor *xc, const struct xrt_system_compositor_info *info)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	c->sys_info = *info;
	c->sys_info_set = true;
	c->legacy_app_tile_scaling = info->legacy_app_tile_scaling;

	// Legacy apps: fix view dims at the actual recommended size the app was told to render at.
	if (info->legacy_app_tile_scaling &&
	    info->legacy_view_width_pixels > 0 && info->legacy_view_height_pixels > 0) {
		c->view_width = info->legacy_view_width_pixels;
		c->view_height = info->legacy_view_height_pixels;
	}

	/*
	 * ADR-047 Amendment 10: the atlas is the instance's worst case — the
	 * per-dimension union over every claimed screen's modes — not only the
	 * head device's, so a window on another screen (whose effective table may
	 * need a larger atlas) fits too. Grown once here, on the app thread with
	 * the session's context current (right after create, which made it).
	 * Not under the hub: there the atlas is the deposit's texture, sized at
	 * create from the head device's modes (a known gap: a screen whose
	 * modes need more than that is not grown for under the GL hub).
	 */
	bool hub_atlas = false;
#ifdef XRT_GL_HUB
	hub_atlas = c->hub.active;
#endif
	if (!hub_atlas && !info->legacy_app_tile_scaling && c->atlas_texture != 0 &&
	    (info->atlas_width_pixels > c->atlas_tex_width || info->atlas_height_pixels > c->atlas_tex_height)) {
		const uint32_t w =
		    info->atlas_width_pixels > c->atlas_tex_width ? info->atlas_width_pixels : c->atlas_tex_width;
		const uint32_t h =
		    info->atlas_height_pixels > c->atlas_tex_height ? info->atlas_height_pixels : c->atlas_tex_height;
		glBindTexture(GL_TEXTURE_2D, c->atlas_texture);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glBindTexture(GL_TEXTURE_2D, 0);
		U_LOG_W(
		    "GL atlas %ux%u -> %ux%u: the instance's worst case over every claimed screen (ADR-047 Amendment "
		    "10)",
		    c->atlas_tex_width, c->atlas_tex_height, w, h);
		c->atlas_tex_width = w;
		c->atlas_tex_height = h;
	}
}

/*
 *
 * #439 Phase 3 — XR_DXR_local_3d_zone authored-mask API (GL leg).
 *
 * GL R8 mask textures authored in-process on the compositor's GL context,
 * frame-serialized with the composite. Tier 1 (set_whole), Tier 2 (set_rects);
 * Tier 3 (acquire_rt) is unimplemented on GL. All entry points serialize on the
 * compositor context being current — the oxr state tracker calls them on the
 * app thread, which shares the context; a real cross-thread/process GL mask
 * would need an explicit context make-current (out of scope for the in-process
 * handle-app consumer this leg targets).
 *
 */

// (Re)allocate the R8 mask texture + FBO at w×h.
static bool
gl_zone_mask_ensure(struct comp_gl_zone_mask *m, uint32_t w, uint32_t h)
{
	if (m->tex != 0 && m->w == w && m->h == h) {
		return true;
	}
	if (m->tex != 0) {
		glDeleteTextures(1, &m->tex);
		m->tex = 0;
	}
	if (m->fbo == 0) {
		glGenFramebuffers(1, &m->fbo);
	}
	glGenTextures(1, &m->tex);
	glBindTexture(GL_TEXTURE_2D, m->tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, w, h, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(GL_TEXTURE_2D, 0);
	glBindFramebuffer(GL_FRAMEBUFFER, m->fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m->tex, 0);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	m->w = w;
	m->h = h;
	return true;
}

extern "C" xrt_result_t
comp_gl_compositor_zone_mask_create(struct xrt_compositor *xc, uint32_t w, uint32_t h, void **out_mask)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	if (out_mask == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	// 0 → runtime picks the client-window dims (the mask is window-sized).
	if (w == 0 || h == 0) {
#ifdef XRT_OS_WINDOWS
		uint32_t cw = 0, ch = 0;
		if (gl_client_geometry(c, &cw, &ch, NULL)) {
			w = cw;
			h = ch;
		}
#endif
		if (w == 0 || h == 0) {
			w = c->tile_columns * c->view_width;
			h = c->tile_rows * c->view_height;
		}
	}
	if (w == 0 || h == 0) {
		return XRT_ERROR_ALLOCATION;
	}

	struct comp_gl_zone_mask *m = U_TYPED_CALLOC(struct comp_gl_zone_mask);
	if (m == NULL) {
		return XRT_ERROR_ALLOCATION;
	}
	if (!gl_zone_mask_ensure(m, w, h)) {
		free(m);
		return XRT_ERROR_ALLOCATION;
	}
	// Default to all-3D (M=1): an unauthored-but-submitted mask = full weave.
	glBindFramebuffer(GL_FRAMEBUFFER, m->fbo);
	glViewport(0, 0, w, h);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(1.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	U_LOG_W("GL zone_mask_create: %ux%u (client-window px)", w, h);
	*out_mask = m;
	return XRT_SUCCESS;
}

extern "C" xrt_result_t
comp_gl_compositor_zone_mask_set_whole(struct xrt_compositor *xc, void *mask_ptr, bool enable_3d)
{
	(void)xc;
	struct comp_gl_zone_mask *m = (struct comp_gl_zone_mask *)mask_ptr;
	if (m == NULL || m->fbo == 0) {
		return XRT_ERROR_ALLOCATION;
	}
	glBindFramebuffer(GL_FRAMEBUFFER, m->fbo);
	glViewport(0, 0, m->w, m->h);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(enable_3d ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	return XRT_SUCCESS;
}

extern "C" xrt_result_t
comp_gl_compositor_zone_mask_set_rects(struct xrt_compositor *xc,
                                       void *mask_ptr,
                                       uint32_t count,
                                       const struct xrt_rect *rects)
{
	(void)xc;
	struct comp_gl_zone_mask *m = (struct comp_gl_zone_mask *)mask_ptr;
	if (m == NULL || m->fbo == 0 || (count > 0 && rects == NULL)) {
		return XRT_ERROR_ALLOCATION;
	}
	// M=0 everywhere, then M=1 inside the surviving rects (3D islands). Flip Y
	// from window top-left to the bottom-left GL framebuffer.
	glBindFramebuffer(GL_FRAMEBUFFER, m->fbo);
	glViewport(0, 0, m->w, m->h);
	glDisable(GL_SCISSOR_TEST);
	glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
	glClear(GL_COLOR_BUFFER_BIT);

	glEnable(GL_SCISSOR_TEST);
	glClearColor(1.0f, 0.0f, 0.0f, 0.0f);
	for (uint32_t i = 0; i < count; i++) {
		int32_t left = rects[i].offset.w;
		int32_t top = rects[i].offset.h;
		int32_t rw = rects[i].extent.w;
		int32_t rh = rects[i].extent.h;
		if (rw <= 0 || rh <= 0) {
			continue;
		}
		if (left < 0) {
			rw += left;
			left = 0;
		}
		if (top < 0) {
			rh += top;
			top = 0;
		}
		if (left + rw > (int32_t)m->w) {
			rw = (int32_t)m->w - left;
		}
		if (top + rh > (int32_t)m->h) {
			rh = (int32_t)m->h - top;
		}
		if (rw <= 0 || rh <= 0) {
			continue;
		}
		int32_t gl_y = (int32_t)m->h - (top + rh);
		glScissor(left, gl_y, rw, rh);
		glClear(GL_COLOR_BUFFER_BIT);
	}
	glDisable(GL_SCISSOR_TEST);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	return XRT_SUCCESS;
}

extern "C" xrt_result_t
comp_gl_compositor_zone_mask_acquire_rt(
    struct xrt_compositor *xc, void *mask_ptr, void **out_texture, uint32_t *out_w, uint32_t *out_h)
{
	(void)xc;
	(void)mask_ptr;
	(void)out_texture;
	(void)out_w;
	(void)out_h;
	// Tier 3 (app-authored RT) is unimplemented on the GL leg.
	return XRT_ERROR_NOT_IMPLEMENTED;
}

extern "C" xrt_result_t
comp_gl_compositor_zone_mask_submit(struct xrt_compositor *xc, void *mask_ptr)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	struct comp_gl_zone_mask *m = (struct comp_gl_zone_mask *)mask_ptr;
	if (m == NULL || m->tex == 0) {
		return XRT_ERROR_ALLOCATION;
	}
	// Same-context authoring → the composite samples m->tex directly; no
	// staged copy needed. Sticky last-submit-wins.
	m->submitted = true;
	c->active_zone_mask = m;
	c->zone_publish_seq++; // #224 P4: new content generation for the DP publish
	return XRT_SUCCESS;
}

extern "C" void
comp_gl_compositor_zone_mask_destroy(struct xrt_compositor *xc, void *mask_ptr)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	struct comp_gl_zone_mask *m = (struct comp_gl_zone_mask *)mask_ptr;
	if (m == NULL) {
		return;
	}
	if (c->active_zone_mask == m) {
		c->active_zone_mask = NULL;
	}
	// XR_DXR_display_zones: never leave a dangling frame-wish reference.
	if (c->frame_wish == m) {
		c->frame_wish = NULL;
	}
	// #224 P4: drop the seq-dedup cache (pointer may be reused by a future
	// alloc) and any per-frame publish source borrowed from this mask.
	if (c->zone_frame_wish_last == m) {
		c->zone_frame_wish_last = NULL;
	}
	if (c->zone_publish_tex == m->tex) {
		c->zone_publish_tex = 0;
	}
	if (m->tex != 0) {
		glDeleteTextures(1, &m->tex);
	}
	if (m->fbo != 0) {
		glDeleteFramebuffers(1, &m->fbo);
	}
	free(m);
}

extern "C" void
comp_gl_compositor_zones_set_frame_wish(struct xrt_compositor *xc, void *mask)
{
	struct comp_gl_compositor *c = gl_comp(xc);

	// Per-frame reference (XR_DXR_display_zones): oxr sets this on every
	// zones frame before layer_commit, NULL meaning auto-derive. Consumed
	// by the commit's composite; harmlessly stale on zero-zone frames (the
	// zones branch never reads it there).
	c->frame_wish = (struct comp_gl_zone_mask *)mask;
}

extern "C" bool
comp_gl_compositor_get_recommended_view_size(struct xrt_compositor *xc, uint32_t *out_w, uint32_t *out_h)
{
	struct comp_gl_compositor *c = gl_comp(xc);
	if (out_w == NULL || out_h == NULL || c->view_width == 0 || c->view_height == 0) {
		return false;
	}
	*out_w = c->view_width;
	*out_h = c->view_height;
	return true;
}

#ifdef __APPLE__
/*!
 * #2671 (macOS): the view's visibility changed (the tracker's thread,
 * transitions only). Hidden: the lens wish is 2D; visible: the session's own
 * choice comes back, never a forced 3D. Under dp_swap_mutex like the app-thread
 * request, so the two cannot interleave.
 */
static void
gl_visibility_changed_macos(void *userdata, bool hidden)
{
	struct comp_gl_compositor *c = (struct comp_gl_compositor *)userdata;
	os_mutex_lock(&c->dp_swap_mutex);
	c->window_hidden = hidden;
	if (c->display_processor != NULL) {
		xrt_display_processor_gl_request_display_mode(c->display_processor, c->session_wants_3d && !hidden);
	}
	os_mutex_unlock(&c->dp_swap_mutex);
}
#endif

bool
comp_gl_compositor_window_hidden(struct xrt_compositor *xc)
{
#if defined(XRT_OS_WINDOWS) || defined(__APPLE__)
	return xc != NULL && u_window_visibility_hidden(gl_comp(xc)->visibility);
#else
	(void)xc;
	return false;
#endif
}

void
comp_gl_compositor_set_session_demoted(struct xrt_compositor *xc, bool demoted)
{
#ifdef XRT_GL_HUB
	if (xc == NULL) {
		return;
	}
	struct comp_gl_compositor *c = gl_comp(xc);
	// The hub's lifetime is guarded by it, as in gl_visibility_changed.
	os_mutex_lock(&c->dp_swap_mutex);
	if (c->hub.active) {
		comp_hub_d3d11_set_session_demoted(c->hub.split, demoted);
	}
	os_mutex_unlock(&c->dp_swap_mutex);
#else
	(void)xc;
	(void)demoted;
#endif
}

const struct u_window_visibility *
comp_gl_compositor_window_visibility(struct xrt_compositor *xc)
{
#if defined(XRT_OS_WINDOWS) || defined(__APPLE__)
	return xc != NULL ? gl_comp(xc)->visibility : NULL;
#else
	(void)xc;
	return NULL;
#endif
}

bool
comp_gl_compositor_request_display_mode(struct xrt_compositor *xc, bool enable_3d)
{
	if (xc == NULL) {
		return false;
	}

	struct comp_gl_compositor *c = gl_comp(xc);

	// Multi-screen M6: the weave may swap the primary DP (ADR-047 Amendment 2).
	os_mutex_lock(&c->dp_swap_mutex);
	bool ok = false;
#if defined(XRT_OS_WINDOWS) || defined(__APPLE__)
	// #2671: recorded on every route, so a hidden window's return restores it.
	c->session_wants_3d = enable_3d;
#endif
#ifdef XRT_GL_HUB
	c->hub.want_3d = enable_3d;
	if (c->hub.active) {
		ok = comp_hub_d3d11_request_display_mode(c->hub.split, enable_3d);
	} else
#endif
	    if (c->display_processor != NULL) {
		bool dp_3d = enable_3d;
#ifdef XRT_OS_WINDOWS
		// #2247: the primary screen stays 2D while the window has wholly left
		// it; the weave restores the session's mode when it returns. #2671:
		// likewise while the window is hidden; the visibility callback restores it.
		dp_3d = dp_3d && !c->seg_primary_uncovered && !c->window_hidden;
#elif defined(__APPLE__)
		// #2671: 2D while the window is hidden; the visibility callback
		// restores the session's choice when it can be seen again.
		dp_3d = dp_3d && !c->window_hidden;
#endif
		ok = xrt_display_processor_gl_request_display_mode(c->display_processor, dp_3d);
	}
	os_mutex_unlock(&c->dp_swap_mutex);
	return ok;
}

void
comp_gl_compositor_set_eye_tracking_mode(struct xrt_compositor *xc, uint32_t mode)
{
	if (xc == NULL) {
		return;
	}

	struct comp_gl_compositor *c = gl_comp(xc);

	os_mutex_lock(&c->dp_swap_mutex);
	c->eye_tracking_mode_set = true; // re-sent to a swapped-in primary DP (M6)
	c->eye_tracking_mode = mode;
#ifdef XRT_GL_HUB
	if (c->hub.active) {
		comp_hub_d3d11_set_eye_tracking_mode(c->hub.split, mode);
	}
#endif
	if (c->display_processor != NULL) {
		xrt_display_processor_gl_set_eye_tracking_mode(c->display_processor, mode);
	}
	os_mutex_unlock(&c->dp_swap_mutex);
}

bool
comp_gl_compositor_get_predicted_eye_positions(struct xrt_compositor *xc,
                                               struct xrt_eye_positions *out_eye_pos)
{
	if (xc == NULL || out_eye_pos == NULL) {
		return false;
	}

	struct comp_gl_compositor *c = gl_comp(xc);

	os_mutex_lock(&c->dp_swap_mutex);
	bool ok = c->display_processor != NULL &&
	          xrt_display_processor_gl_get_predicted_eye_positions(c->display_processor, out_eye_pos);
#ifdef XRT_GL_HUB
	if (c->hub.active) {
		ok = comp_hub_d3d11_get_predicted_eye_positions(c->hub.split, out_eye_pos);
	}
#endif
	os_mutex_unlock(&c->dp_swap_mutex);
	if (ok && out_eye_pos->valid) {
		// N6 Part 1 (#2144): keyed by the time it was asked.
		u_eye_history_push(&c->eye_hist, out_eye_pos, (int64_t)os_monotonic_get_ns());
	}
	return ok;
}

bool
comp_gl_compositor_get_eye_positions_at(struct xrt_compositor *xc,
                                        int64_t target_ns,
                                        struct xrt_eye_positions *out_eye_pos)
{
	if (xc == NULL || out_eye_pos == NULL) {
		return false;
	}
	struct comp_gl_compositor *c = gl_comp(xc);

	// N6 Part 1 (#2144): a DP WITHOUT the target-time slot keeps today's
	// behaviour exactly — its own get_predicted_eye_positions answer,
	// unchanged (it is already vendor-predicted; sampling it again at the
	// target would double the horizon). Only a DP that HAS the slot gets
	// display-time sampling; if that slot fails, the ring is read at the
	// target CLAMPED to its newest sample (never extrapolated).
	os_mutex_lock(&c->dp_swap_mutex);
	bool has = xrt_display_processor_gl_has_eye_positions_at(c->display_processor);
	bool ok = has && xrt_display_processor_gl_get_eye_positions_at(c->display_processor, target_ns, out_eye_pos);
#ifdef XRT_GL_HUB
	if (c->hub.active) {
		has = comp_hub_d3d11_has_eye_positions_at(c->hub.split);
		ok = has && comp_hub_d3d11_get_eye_positions_at(c->hub.split, target_ns, out_eye_pos);
	}
#endif
	os_mutex_unlock(&c->dp_swap_mutex);
	if (ok && out_eye_pos->valid) {
		return true;
	}
	if (has && u_eye_history_get_clamped(&c->eye_hist, target_ns, out_eye_pos) != U_EYE_HISTORY_RESULT_EMPTY) {
		return out_eye_pos->valid;
	}
	return comp_gl_compositor_get_predicted_eye_positions(xc, out_eye_pos) && out_eye_pos->valid;
}

bool
comp_gl_compositor_slot_holds_other_screen(struct xrt_compositor *xc)
{
#ifdef XRT_OS_WINDOWS
	if (xc == NULL) {
		return false;
	}
	struct comp_gl_compositor *c = gl_comp(xc);
	bool other = false;
	os_mutex_lock(&c->dp_swap_mutex); // hub.split's lifetime
#ifdef XRT_GL_HUB
	if (c->hub.active) {
		other = comp_hub_d3d11_slot_holds_other_screen(c->hub.split);
	} else
#endif
	{
		other = comp_segments_away_slot_other(&c->seg_away);
	}
	os_mutex_unlock(&c->dp_swap_mutex);
	return other;
#else
	(void)xc;
	return false;
#endif
}

void
comp_gl_compositor_set_screens(struct xrt_compositor *xc,
                               const struct xrt_screen_list *list,
                               const struct xrt_system_compositor_info *info,
                               uint64_t pinned_display_id)
{
#ifdef XRT_OS_WINDOWS
	if (xc == NULL || list == NULL || info == NULL) {
		return;
	}
	struct comp_gl_compositor *c = gl_comp(xc);
	// #2671: the 3D screen the visibility check clips the window to, and every
	// screen a segment DP may weave (each judged on the window's part there).
	u_window_visibility_set_panel(c->visibility, info->display_device_name);
	u_window_visibility_set_screen_list(c->visibility, list);
	struct xrt_screen_list *copy = U_TYPED_CALLOC(struct xrt_screen_list);
	struct xrt_system_compositor_info *info_copy = U_TYPED_CALLOC(struct xrt_system_compositor_info);
	if (copy == NULL || info_copy == NULL) {
		free(copy);
		free(info_copy);
		return;
	}
	*copy = *list;
	*info_copy = *info;

	// The weave (app thread's layer_commit and the repaint thread) runs under
	// c->mutex; the manager is rebuilt there, with the GL context current, on
	// the next weave — never here.
	os_mutex_lock(&c->mutex);
	c->seg_rebuild = true;
	free(c->seg_screens);
	c->seg_screens = copy;
	free(c->seg_sys_info);
	c->seg_sys_info = info_copy;
	c->seg_pinned_display_id = pinned_display_id;
	// ...and nothing may frame views from the old table meanwhile.
	os_mutex_lock(&c->seg_pub_mutex);
	memset(&c->seg_pub, 0, sizeof(c->seg_pub));
	os_mutex_unlock(&c->seg_pub_mutex);
#ifdef XRT_GL_HUB
	// #2317 P3: under the hub the D3D11 segment manager on the hub's device
	// segments the window (ADR-047 Amendment 1); the GL copy above stays for
	// the native legs after a retire.
	if (c->hub.active) {
		comp_hub_d3d11_set_screens(c->hub.split, list, info, pinned_display_id);
	}
#endif
	os_mutex_unlock(&c->mutex);
#else
	(void)xc;
	(void)list;
	(void)info;
	(void)pinned_display_id;
#endif
}

bool
comp_gl_compositor_get_segment_metrics(struct xrt_compositor *xc, struct xrt_segment_metrics *out)
{
	if (out == NULL) {
		return false;
	}
	memset(out, 0, sizeof(*out));
#ifdef XRT_OS_WINDOWS
	if (xc == NULL) {
		return false;
	}
	struct comp_gl_compositor *c = gl_comp(xc);
#ifdef XRT_GL_HUB
	{
		bool hub_ok = false;
		os_mutex_lock(&c->dp_swap_mutex);
		const bool hub_on = c->hub.active;
		if (hub_on) {
			// ADR-047 Amendment 10: a valid effective table is an answer too.
			(void)comp_hub_d3d11_get_segment_metrics(c->hub.split, out);
			hub_ok = out->count > 0 || out->table.valid;
		}
		os_mutex_unlock(&c->dp_swap_mutex);
		if (hub_on) {
			return hub_ok;
		}
	}
#endif
	os_mutex_lock(&c->seg_pub_mutex);
	*out = c->seg_pub;
	// The eyes are predicted NOW, per segment: the primary from the session's
	// own DP, every other screen from its segment DP (guarded against the
	// weave destroying it: the manager is swapped under this same lock).
	for (uint32_t k = 0; k < out->count && k < XRT_MAX_SEGMENTS; k++) {
		struct xrt_segment_metric *s = &out->seg[k];
		if (s->is_primary) {
			os_mutex_lock(&c->dp_swap_mutex);
			s->have_eyes =
			    c->display_processor != NULL &&
			    xrt_display_processor_gl_get_predicted_eye_positions(c->display_processor, &s->eyes) &&
			    s->eyes.valid;
			os_mutex_unlock(&c->dp_swap_mutex);
		} else {
			s->have_eyes = comp_gl_segments_get_eyes(c->segments, s->screen_id, &s->eyes);
		}
	}
	os_mutex_unlock(&c->seg_pub_mutex);
	// ADR-047 Amendment 10: a valid effective table is an answer too (the
	// window wholly back on the session screen during the dwell).
	return out->count > 0 || out->table.valid;
#else
	(void)xc;
	return false;
#endif
}

void
comp_gl_compositor_set_view_routing(struct xrt_compositor *xc, const struct xrt_segment_view_routing *routing)
{
#ifdef XRT_OS_WINDOWS
	if (xc == NULL || routing == NULL) {
		return;
	}
	struct comp_gl_compositor *c = gl_comp(xc);
	os_mutex_lock(&c->seg_pub_mutex);
	c->seg_route = *routing;
	os_mutex_unlock(&c->seg_pub_mutex);
#else
	(void)xc;
	(void)routing;
#endif
}

void
comp_gl_compositor_set_texture_target(struct xrt_compositor *xc,
                                      bool for_locate,
                                      void *reference_window,
                                      int32_t x,
                                      int32_t y,
                                      uint32_t w,
                                      uint32_t h,
                                      uint64_t flags)
{
#ifdef XRT_OS_WINDOWS
	if (xc == NULL || w == 0 || h == 0) {
		return;
	}
	struct comp_gl_compositor *c = gl_comp(xc);
	if (!gl_tt_bound(c)) {
		return;
	}
	os_mutex_lock(&c->tt.mutex);
	if (for_locate) {
		// Frames only this locate's views; never the weave.
		c->tt.locate = c->tt.frame;
		c->tt.locate.ref = reference_window;
		c->tt.locate.x = x;
		c->tt.locate.y = y;
		c->tt.locate.w = w;
		c->tt.locate.h = h;
		c->tt.locate.flags = flags;
		c->tt.locate_valid = true;
		os_mutex_unlock(&c->tt.mutex);
		return;
	}
	if (reference_window != c->tt.frame.ref) {
		// Dock / undock / full screen: takes effect on this frame, nothing recreated.
		U_LOG_W("ADR-060: texture target reference window %p -> %p", c->tt.frame.ref, reference_window);
	}
	c->tt.frame.ref = reference_window;
	c->tt.frame.x = x;
	c->tt.frame.y = y;
	c->tt.frame.w = w;
	c->tt.frame.h = h;
	c->tt.frame.flags = flags; // advisory (DRAGGING): reserved, no consumer yet (ADR-060 decision 5)
	os_mutex_unlock(&c->tt.mutex);
#else
	(void)xc;
	(void)for_locate;
	(void)reference_window;
	(void)x;
	(void)y;
	(void)w;
	(void)h;
	(void)flags;
#endif
}

void
comp_gl_compositor_end_texture_target_locate(struct xrt_compositor *xc)
{
#ifdef XRT_OS_WINDOWS
	if (xc == NULL) {
		return;
	}
	struct comp_gl_compositor *c = gl_comp(xc);
	if (!gl_tt_bound(c)) {
		return;
	}
	os_mutex_lock(&c->tt.mutex);
	c->tt.locate_valid = false;
	os_mutex_unlock(&c->tt.mutex);
#else
	(void)xc;
#endif
}

bool
comp_gl_compositor_get_texture_target_state(struct xrt_compositor *xc, struct comp_texture_target_state *out)
{
#ifdef XRT_OS_WINDOWS
	if (xc == NULL || out == NULL) {
		return false;
	}
	struct comp_gl_compositor *c = gl_comp(xc);
	if (!gl_tt_bound(c)) {
		return false;
	}
	os_mutex_lock(&c->tt.mutex);
	*out = c->tt.state;
	os_mutex_unlock(&c->tt.mutex);
	if (!out->valid) {
		// Nothing woven yet: still say which path the session took.
		out->flags = c->tt.windowless ? COMP_TEXTURE_TARGET_STATE_WINDOWLESS_PHASE
		                              : (c->tt.anchor_fallback ? COMP_TEXTURE_TARGET_STATE_ANCHOR_FALLBACK : 0);
	}
	return true;
#else
	(void)xc;
	(void)out;
	return false;
#endif
}

bool
comp_gl_compositor_get_window_metrics(struct xrt_compositor *xc,
                                      struct xrt_window_metrics *out_metrics)
{
	if (xc == NULL || out_metrics == NULL) {
		return false;
	}

	struct comp_gl_compositor *c = gl_comp(xc);
	memset(out_metrics, 0, sizeof(*out_metrics));

#ifdef XRT_OS_WINDOWS
	if (!c->sys_info_set || c->hwnd == NULL) {
		return false;
	}

	float disp_w_m = c->sys_info.display_width_m;
	float disp_h_m = c->sys_info.display_height_m;
	uint32_t disp_px_w = c->sys_info.display_pixel_width;
	uint32_t disp_px_h = c->sys_info.display_pixel_height;
	if (disp_px_w == 0 || disp_px_h == 0 || disp_w_m <= 0 || disp_h_m <= 0) {
		return false;
	}

	// The texture target's (bound — ADR-060 §2, framed to a locate in flight
	// that chained one) or the window's client size and desktop origin.
	uint32_t win_px_w = 0;
	uint32_t win_px_h = 0;
	POINT client_origin = {0, 0};
	if (gl_tt_bound(c)) {
		if (!gl_client_geometry(c, &win_px_w, &win_px_h, &client_origin, /* for_locate */ true)) {
			return false;
		}
	} else {
		// Unbound: byte for byte the read this function made before #2721.
		RECT rect;
		if (!GetClientRect(c->hwnd, &rect)) {
			return false;
		}
		win_px_w = (uint32_t)(rect.right - rect.left);
		win_px_h = (uint32_t)(rect.bottom - rect.top);
		ClientToScreen(c->hwnd, &client_origin);
	}
	if (win_px_w == 0 || win_px_h == 0) {
		return false;
	}

	float pixel_size_x = disp_w_m / (float)disp_px_w;
	float pixel_size_y = disp_h_m / (float)disp_px_h;

	// The panel's desktop origin. ClientToScreen is in virtual-desktop
	// coordinates, so the window centre must be measured from the panel's
	// top-left, not from (0,0) — on a panel that is not the leftmost/topmost
	// monitor (a G90XF at x=1920 beside a laptop panel) the old (0,0) origin
	// put every window ~one monitor-width off-centre and shifted the Kooima
	// frustum. Same query and arithmetic as the D3D12/D3D11 paths. A DP that
	// cannot answer falls back to the panel origin the system compositor info
	// carries (XR_DXR_display_info's panel rect, the VK path's fallback too):
	// measuring from (0,0) instead is silently one monitor-width off on such a
	// box, which is what a Leia GL DP on the SR v2 API produced (it answered
	// nothing when not bound per-screen).
	int32_t disp_left = c->sys_info.display_screen_left;
	int32_t disp_top = c->sys_info.display_screen_top;
	if (c->display_processor != NULL) {
		uint32_t dp_px_w = 0;
		uint32_t dp_px_h = 0;
		int32_t dp_left = 0;
		int32_t dp_top = 0;
		if (xrt_display_processor_gl_get_display_pixel_info(c->display_processor, &dp_px_w, &dp_px_h,
		                                                     &dp_left, &dp_top) &&
		    dp_px_w > 0 && dp_px_h > 0) {
			disp_left = dp_left;
			disp_top = dp_top;
		}
	}

	out_metrics->display_width_m = disp_w_m;
	out_metrics->display_height_m = disp_h_m;
	out_metrics->display_pixel_width = disp_px_w;
	out_metrics->display_pixel_height = disp_px_h;
	out_metrics->display_screen_left = disp_left;
	out_metrics->display_screen_top = disp_top;

	out_metrics->window_pixel_width = win_px_w;
	out_metrics->window_pixel_height = win_px_h;
	out_metrics->window_screen_left = (int32_t)client_origin.x;
	out_metrics->window_screen_top = (int32_t)client_origin.y;

	out_metrics->window_width_m = (float)win_px_w * pixel_size_x;
	out_metrics->window_height_m = (float)win_px_h * pixel_size_y;

	float win_center_px_x = (float)(client_origin.x - disp_left) + (float)win_px_w / 2.0f;
	float win_center_px_y = (float)(client_origin.y - disp_top) + (float)win_px_h / 2.0f;
	float disp_center_px_x = (float)disp_px_w / 2.0f;
	float disp_center_px_y = (float)disp_px_h / 2.0f;

	out_metrics->window_center_offset_x_m = (win_center_px_x - disp_center_px_x) * pixel_size_x;
	out_metrics->window_center_offset_y_m = -((win_center_px_y - disp_center_px_y) * pixel_size_y);

	out_metrics->valid = true;
	return true;
#elif defined(__APPLE__)
	if (!c->sys_info_set || c->macos_window == NULL) {
		return false;
	}

	float disp_w_m = c->sys_info.display_width_m;
	float disp_h_m = c->sys_info.display_height_m;
	uint32_t disp_px_w = c->sys_info.display_pixel_width;
	uint32_t disp_px_h = c->sys_info.display_pixel_height;
	if (disp_px_w == 0 || disp_px_h == 0 || disp_w_m <= 0 || disp_h_m <= 0) {
		return false;
	}

	uint32_t win_px_w = 0, win_px_h = 0;
	comp_gl_window_macos_get_dimensions(c->macos_window, &win_px_w, &win_px_h);
	if (win_px_w == 0 || win_px_h == 0) {
		return false;
	}

	float pixel_size_x = disp_w_m / (float)disp_px_w;
	float pixel_size_y = disp_h_m / (float)disp_px_h;

	out_metrics->display_width_m = disp_w_m;
	out_metrics->display_height_m = disp_h_m;
	out_metrics->display_pixel_width = disp_px_w;
	out_metrics->display_pixel_height = disp_px_h;
	out_metrics->display_screen_left = 0;
	out_metrics->display_screen_top = 0;

	out_metrics->window_pixel_width = win_px_w;
	out_metrics->window_pixel_height = win_px_h;

	out_metrics->window_width_m = (float)win_px_w * pixel_size_x;
	out_metrics->window_height_m = (float)win_px_h * pixel_size_y;

	// Window centre offset within the display: real on-screen position when
	// available (so window-relative 3D tracks window moves), else centred.
	// Mirrors the VK native / Metal macOS paths (#524).
	float disp_center_px_x = (float)disp_px_w / 2.0f;
	float disp_center_px_y = (float)disp_px_h / 2.0f;
	float win_center_px_x = disp_center_px_x;
	float win_center_px_y = disp_center_px_y;
	int32_t win_left = 0, win_top = 0;
	if (comp_gl_window_macos_get_screen_position(c->macos_window, &win_left, &win_top)) {
		win_center_px_x = (float)win_left + (float)win_px_w / 2.0f;
		win_center_px_y = (float)win_top + (float)win_px_h / 2.0f;
	}
	out_metrics->window_screen_left = win_left;
	out_metrics->window_screen_top = win_top;

	out_metrics->window_center_offset_x_m = (win_center_px_x - disp_center_px_x) * pixel_size_x;
	out_metrics->window_center_offset_y_m = -((win_center_px_y - disp_center_px_y) * pixel_size_y);

	out_metrics->valid = true;
	return true;
#else
	(void)c;
	return false;
#endif
}

xrt_result_t
comp_gl_compositor_create(struct xrt_device *xdev,
                          void *window_handle,
                          void *gl_context,
                          void *gl_display,
                          void *dp_factory_gl,
                          void *dp_factory_d3d11,
                          void *shared_texture_handle,
                          bool transparent_background,
                          int32_t display_screen_left,
                          int32_t display_screen_top,
                          const struct comp_texture_target_info *texture_target,
                          struct xrt_compositor_native **out_xcn)
{
	struct comp_gl_compositor *c = U_TYPED_CALLOC(struct comp_gl_compositor);
	c->xdev = xdev;
	c->transparent_background = transparent_background;
	(void)dp_factory_d3d11; // #2317 P3: the D3D11 hub's weaver (Windows; unused under DXR_HUB=0)

	// #868: before ANY path that can reach gl_compositor_destroy — it joins the
	// repaint thread and destroys this mutex, so both must be valid even on the
	// earliest create failure.
	os_mutex_init(&c->mutex);
	os_mutex_init(&c->cursor_measure_mutex); // XR_DXR_cursor_depth v7 result (leaf)
	os_thread_helper_init(&c->repaint_thread);
	os_mutex_init(&c->dp_swap_mutex); // multi-screen M6 primary-DP swap
	u_eye_history_init(&c->eye_hist); // N6 Part 1 (#2144)
#ifdef XRT_OS_WINDOWS
	os_mutex_init(&c->seg_pub_mutex);
	os_mutex_init(&c->tt.mutex); // ADR-060 texture target slots (#2721)
#else
	(void)texture_target; // ADR-060 texture target binding: Windows only
#endif

	// Get window dimensions
	uint32_t width = GL_DEFAULT_WIDTH;
	uint32_t height = GL_DEFAULT_HEIGHT;

	if (xdev != NULL && xdev->hmd != NULL &&
	    xdev->hmd->screens[0].w_pixels > 0) {
		width = xdev->hmd->screens[0].w_pixels;
		height = xdev->hmd->screens[0].h_pixels;
	}

	// Save caller's GL context so we can restore after init
#ifdef XRT_OS_WINDOWS
	HDC caller_hdc = wglGetCurrentDC();
	HGLRC caller_hglrc = wglGetCurrentContext();
#elif defined(__APPLE__)
	CGLContextObj caller_cgl_ctx = CGLGetCurrentContext();
#endif

	// Platform-specific context/window setup
#ifdef XRT_OS_WINDOWS
	if (!gl_create_window_and_context(c, window_handle, gl_context, width, height,
	                                  display_screen_left, display_screen_top)) {
		free(c);
		return XRT_ERROR_OPENGL;
	}

	/*
	 * #918 Phase 3 / ADR-037 §3 — THE OPENGL ANSWER, STATED.
	 *
	 * There is no output-device split for OpenGL, and per ADR-037 §5 there
	 * cannot be one on the runtime's terms: OpenGL exposes **no device-selection
	 * API**, so the runtime cannot ask WGL for a different adapter — the per-exe
	 * `UserGpuPreferences` entry is the only lever, and it is the OS's, advisory.
	 *
	 * It CAN, however, usually learn which adapter WGL picked, which is what
	 * #1159 corrected: `GL_EXT_memory_object_win32` has the driver report its own
	 * D3D LUID via `glGetUnsignedBytevEXT(GL_DEVICE_LUID_EXT)`. So `render=` is
	 * the real GL adapter whenever the driver answers, and only falls back to
	 * `UNKNOWN` when it does not — an admitted unknown, never a guess. (This is
	 * why the call moved below gl_create_window_and_context: the query needs a
	 * current context and a loaded GLAD.)
	 *
	 * Either way the split stays disengaged — knowing the adapter is not being
	 * able to choose one — so this path takes rung 2 unconditionally and says so
	 * with the same one line every other compositor emits. There is no
	 * half-engaged state to reach: nothing in this compositor consults a scanout
	 * adapter or creates a second device for the weave.
	 *
	 * #2317 P3: the exception is the D3D11 HUB (the default; DXR_HUB=0 kills it), which needs no
	 * choice either — it READS the GL adapter, puts a D3D11 deposit there, and
	 * moves the weave and present to the hub's device on the scanout adapter.
	 * Stage A1 runs first; while it is up the line below is printed after Stage
	 * A2, with the hub's answer.
	 */
#ifdef XRT_GL_HUB
	struct gl_interop_adapter hub_adapter = {};
	const char *hub_reason = gl_hub_policy() == COMP_SPLIT_GATE_SETTING_DISABLED ? COMP_HUB_REASON_DISABLED_BY_ENV
	                         : !gl_hub_allowed() ? COMP_HUB_REASON_NOT_REQUESTED
	                         : shared_texture_handle != NULL
	                             ? COMP_SPLIT_REASON_SHARED_TEXTURE
	                             : gl_hub_stage_a1(c, xdev, dp_factory_d3d11, transparent_background,
	                                               display_screen_left, display_screen_top, &hub_adapter);
	if (hub_reason != NULL && strcmp(hub_reason, COMP_HUB_REASON_DISABLED_BY_ENV) == 0) {
		U_LOG_W(
		    "hub placement: hub=0 reason=%s — the DXR_HUB kill switch: the GL compositor's own legs weave "
		    "(#2317 P3)",
		    hub_reason);
	} else if (hub_reason != NULL) {
		U_LOG_W("hub placement: hub=0 reason=%s — the GL compositor's own legs weave this session (#2317 P3)",
		        hub_reason);
	}
#endif
	if (!gl_hub_active(c)) {
		gl_log_weave_placement_native(c, xdev, display_screen_left, display_screen_top);
	}

	// Set up the GL→D3D shared-texture present path if a handle was provided.
	// NOTE: this does NOT use WGL_NV_DX_interop2 to weave directly into the
	// shared surface. GL interop write-BACK into the app's shared D3D texture
	// is unreliable on this stack (the GL render target fills, but the bytes
	// never reach the D3D resource — owned or opened, RGBA or BGRA). Instead we
	// weave into a plain GL render texture and bridge the result into the
	// shared surface with glReadPixels → UpdateSubresource (gl_shared_readback_upload),
	// mirroring the runtime's no-interop DComp readback present path.
	if (shared_texture_handle != NULL) {
		// D3D11 device used only to open + upload the app's shared texture, on
		// a deliberately resolved adapter rather than DXGI's default (#1159).
		// Opening the shared resource is the placement oracle — see the comment
		// on gl_create_shared_texture_device().
		if (!gl_create_shared_texture_device(c, shared_texture_handle)) {
			U_LOG_E(
			    "Failed to create a D3D11 device that can open the GL shared texture on ANY "
			    "adapter");
			free(c);
			return XRT_ERROR_OPENGL;
		}

		// Get shared texture dimensions
		D3D11_TEXTURE2D_DESC desc;
		c->dx_shared_texture->GetDesc(&desc);
		c->shared_width = desc.Width;
		c->shared_height = desc.Height;

		// Plain GL render texture the runtime weaves into (no interop). The
		// woven region is read back and uploaded to dx_shared_texture each frame.
		glGenTextures(1, &c->shared_gl_texture);
		glBindTexture(GL_TEXTURE_2D, c->shared_gl_texture);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, (GLsizei)c->shared_width,
		             (GLsizei)c->shared_height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
		glBindTexture(GL_TEXTURE_2D, 0);

		// Dedicated present FBO (see shared_present_fbo): NOT c->fbo, which the
		// DP crop reuses and would clobber.
		glGenFramebuffers(1, &c->shared_present_fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, c->shared_present_fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
		                        c->shared_gl_texture, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);

		c->has_shared_texture = true;
		U_LOG_W("GL shared-texture present: %ux%u (glReadPixels readback bridge)",
		         c->shared_width, c->shared_height);

		// ADR-060 (#2721): latch the texture target binding. Only with a
		// windowHandle (oxr filtered it): the window is this tier's device
		// context and stays the fallback anchor.
		if (texture_target != NULL && texture_target->bound && window_handle != NULL) {
			c->tt.frame.bound = true;
			c->tt.frame.ref = texture_target->reference_window;
			c->tt.frame.x = texture_target->x;
			c->tt.frame.y = texture_target->y;
			c->tt.frame.w = texture_target->w;
			c->tt.frame.h = texture_target->h;
			c->tt.entry = (const struct xrt_dp_registry_entry *)texture_target->windowless_dp_entry;
			U_LOG_W(
			    "ADR-060: texture target binding (gl) — reference window %p, initial rect (%d,%d %ux%u), "
			    "windowHandle kept as the device-context window and fallback anchor",
			    texture_target->reference_window, texture_target->x, texture_target->y, texture_target->w,
			    texture_target->h);
		}
	}
#elif defined(__APPLE__)
	// macOS: create window/context via NSOpenGLView helper
	if (shared_texture_handle != NULL) {
		// Shared IOSurface mode: offscreen GL context, render into IOSurface.
		// Pass the app's real on-screen view (window_handle) so get_dimensions
		// reports the app's window backing — the zones weave output must match
		// the window-space zone layout, not the worst-case IOSurface (mirrors the
		// Metal compositor, which measures the app's bound view).
		xrt_result_t xret = comp_gl_window_macos_create_offscreen(
		    gl_context, window_handle, &c->macos_window);
		if (xret != XRT_SUCCESS) {
			free(c);
			return XRT_ERROR_OPENGL;
		}
		c->owns_window = false;
		comp_gl_window_macos_make_current(c->macos_window);

		// Map the IOSurface to a GL texture
		GLuint io_tex = 0;
		uint32_t io_w = 0, io_h = 0;
		xret = comp_gl_window_macos_map_iosurface(
		    c->macos_window, shared_texture_handle, &io_tex, &io_w, &io_h);
		if (xret != XRT_SUCCESS) {
			free(c);
			return XRT_ERROR_OPENGL;
		}
		c->iosurface_gl_texture = io_tex;
		c->iosurface_width = io_w;
		c->iosurface_height = io_h;

		// Dedicated present FBO (see iosurface_present_fbo): NOT c->fbo, which
		// the DP crop reuses and would clobber. The IOSurface is a
		// GL_TEXTURE_RECTANGLE.
		glGenFramebuffers(1, &c->iosurface_present_fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, c->iosurface_present_fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
		                        GL_TEXTURE_RECTANGLE, c->iosurface_gl_texture, 0);
		glBindFramebuffer(GL_FRAMEBUFFER, 0);

		c->has_shared_iosurface = true;
	} else if (window_handle != NULL) {
		// App provided an NSView — set up external
		xrt_result_t xret = comp_gl_window_macos_setup_external(
		    window_handle, gl_context, &c->macos_window);
		if (xret != XRT_SUCCESS) {
			free(c);
			return XRT_ERROR_OPENGL;
		}
		c->owns_window = false;
		comp_gl_window_macos_make_current(c->macos_window);
	} else {
		// Create our own window
		xrt_result_t xret = comp_gl_window_macos_create(
		    width, height, gl_context, &c->macos_window);
		if (xret != XRT_SUCCESS) {
			free(c);
			return XRT_ERROR_OPENGL;
		}
		c->owns_window = true;
		comp_gl_window_macos_make_current(c->macos_window);
	}
	(void)gl_display;
#else
	(void)shared_texture_handle;
#endif

	// Scale to Retina physical pixels on macOS.
	// width/height are logical points from screens[0]; the atlas texture
	// and rendering resources must match the actual backing resolution.
#ifdef __APPLE__
	{
		float backing_scale = comp_gl_window_macos_get_backing_scale();
		width = (uint32_t)(width * backing_scale);
		height = (uint32_t)(height * backing_scale);
	}
#endif

	// Create display processor via factory.
	// For hosted apps (no external window), use the compositor's own window
	// so the SR SDK GL weaver gets a valid HWND.
	void *dp_window = window_handle;
#ifdef XRT_OS_WINDOWS
	if (dp_window == NULL && c->hwnd != NULL) {
		dp_window = (void *)c->hwnd;
	}
#endif
#ifdef XRT_GL_HUB
	// #2317 P3: a retire (or a Stage A2 refusal) stands the GL DP up later.
	c->hub.dp_factory_gl = dp_factory_gl;
	c->hub.dp_window = dp_window;
#endif
	// Under the hub the HWND's weaver is the hub's D3D11 one (one per window).
	if (!gl_hub_active(c)) {
		bool made = false;
#ifdef XRT_OS_WINDOWS
		// ADR-060 §6 (#2721): a bound texture session tries a windowless DP
		// first (a texture session never takes the hub).
		if (gl_tt_bound(c)) {
			made = gl_tt_make_windowless_dp(c);
			if (!made) {
				c->tt.anchor_fallback = true; // bound implies a windowHandle on this tier
				U_LOG_W(
				    "ADR-060: texture target cannot phase windowless — the windowHandle anchor carries "
				    "the "
				    "weave (SPEC_VERSION 8 path); the rect still defines the canvas");
			}
		}
#endif
		if (!made) {
			gl_create_gl_dp(c, dp_factory_gl, dp_window, false);
		}
	}

	// Transparent-background present path (Windows). Gated on an app-provided
	// HWND (the app must carry WS_EX_NOREDIRECTIONBITMAP); runtime-hosted GL
	// windows are out of scope for now. Any setup failure leaves dcomp_active
	// false and the compositor falls back to the opaque SwapBuffers path.
	// See gl_setup_dcomp_present() for the architecture.
#ifdef XRT_OS_WINDOWS
	if (c->transparent_background && c->hwnd != NULL && !c->owns_window) {
		uint32_t tw = c->tile_columns * c->view_width;
		uint32_t th = c->tile_rows * c->view_height;
		RECT rc;
		if (GetClientRect(c->hwnd, &rc)) {
			uint32_t ww = (uint32_t)(rc.right - rc.left);
			uint32_t wh = (uint32_t)(rc.bottom - rc.top);
			if (ww > 0 && wh > 0) {
				tw = ww;
				th = wh;
			}
		}
		if (!gl_setup_dcomp_present(c, c->hwnd, tw, th)) {
			c->dcomp_active = false; // stay opaque
		}
	}
#else
	(void)transparent_background;
#endif

	// Initialize GL resources (atlas worst-case sized, crop before DP per-frame)
	if (!gl_init_resources(c, width, height)) {
#ifdef XRT_GL_HUB
		comp_hub_d3d11_destroy(&c->hub.split);
		if (hub_adapter.adapter != NULL) {
			hub_adapter.adapter->Release();
		}
#endif
		free(c);
		return XRT_ERROR_OPENGL;
	}

#ifdef XRT_GL_HUB
	// #2317 P3 Stage A2: the deposit (atlas-sized) and the ingress. A refusal
	// here is the native leg, whose DP was skipped above: stand it up now.
	if (c->hub.active) {
		hub_reason = gl_hub_stage_a2(c, &hub_adapter);
		if (hub_reason != NULL) {
			U_LOG_W("hub placement: hub=0 reason=%s (#2317 P3)", hub_reason);
			gl_log_weave_placement_native(c, xdev, display_screen_left, display_screen_top);
			gl_create_gl_dp(c, dp_factory_gl, dp_window, false);
		} else {
			gl_hub_log_placement(c, xdev, display_screen_left, display_screen_top);
		}
	}
#endif

#ifdef XRT_OS_WINDOWS
	// #2405: the runtime-owned window phase-snaps while the user drags it, as
	// on the D3D11 leg. Armed once; the provider answers "no snap" while no
	// GL DP exists (hub-owned weave, a DP still owed after a retire).
	if (c->owns_window && c->own_window != NULL) {
		comp_d3d11_window_set_snap_provider(c->own_window, gl_compositor_snap_window_rect_cb, c);
	}
#endif

	// Create HUD overlay for runtime-owned windows
	if (c->owns_window) {
		u_hud_create(&c->hud, width);
	}

	// Set up compositor interface
	struct xrt_compositor *xc = &c->base.base;
	xc->get_swapchain_create_properties = gl_compositor_get_swapchain_create_properties;
	xc->create_swapchain = gl_compositor_create_swapchain;
	xc->begin_session = gl_compositor_begin_session;
	xc->end_session = gl_compositor_end_session;
	xc->predict_frame = gl_compositor_predict_frame;
	xc->mark_frame = gl_compositor_mark_frame;
	xc->wait_frame = gl_compositor_wait_frame;
	xc->begin_frame = gl_compositor_begin_frame;
	xc->discard_frame = gl_compositor_discard_frame;
	xc->layer_begin = gl_compositor_layer_begin;
	xc->layer_projection = gl_compositor_layer_projection;
	xc->layer_projection_depth = gl_compositor_layer_projection_depth;
	xc->layer_quad = gl_compositor_layer_quad;
	// #1544: the GL lane advertises the KHR layer extensions instance-wide;
	// a NULL slot must fail the layer, not the process.
	xc->layer_cube = gl_compositor_layer_cube;
	xc->layer_cylinder = gl_compositor_layer_cylinder;
	xc->layer_equirect1 = gl_compositor_layer_equirect1;
	xc->layer_equirect2 = gl_compositor_layer_equirect2;
	xc->layer_window_space = gl_compositor_layer_window_space;
	xc->layer_local_2d = gl_compositor_layer_local_2d;
	xc->layer_zone_3d = gl_compositor_layer_zone_3d;
	xc->layer_commit = gl_compositor_layer_commit;
	xc->destroy = gl_compositor_destroy;

	// Set formats
	gl_compositor_set_formats(c);

	// Visibility/focus flags for state transitions
	xc->info.initial_visible = true;
	xc->info.initial_focused = true;

	// Install MCP capture_frame hook + arm the trigger-file path (#210).
	// Last, once nothing below can fail (#2623): the hook is a process
	// global, and an earlier failure return frees c without uninstalling it.
	mcp_capture_init(&c->mcp_capture);
	mcp_capture_install(&c->mcp_capture);

#ifdef XRT_OS_WINDOWS
	// #2671: the window's visibility drives the lens wish. Last, so the DP or
	// the hub exists before the first transition can reach them; the 3D
	// screen's name arrives with set_screens. Texture targets without a
	// window get no tracker (NULL = always visible).
	c->visibility = u_window_visibility_create((void *)c->hwnd, NULL, "gl", gl_visibility_changed, c);
#ifdef XRT_GL_HUB
	// The hub's segment DPs on other 3D screens follow the window's part there.
	comp_hub_d3d11_set_visibility(c->hub.split, c->visibility);
#endif
#elif defined(__APPLE__)
	// #2671: the view's visibility drives the lens wish (the app's bound
	// NSView, or the runtime's own window's view). Last, so the DP exists
	// before the first transition. Not for a shared-IOSurface texture session:
	// its app presents, and the runtime shows no window of its own.
	if (!c->has_shared_iosurface && c->macos_window != NULL) {
		void *vis_view = comp_gl_window_macos_get_view(c->macos_window);
		if (vis_view != NULL) {
			c->visibility =
			    u_window_visibility_create(vis_view, NULL, "gl", gl_visibility_changed_macos, c);
		}
	}
#endif

	*out_xcn = &c->base;

	// Restore caller's GL context (don't leave compositor's context current)
#ifdef XRT_OS_WINDOWS
	gl_restore_caller_context("create", caller_hdc, caller_hglrc);
	// Store app's context for restore in layer_commit
	c->app_hdc = (HDC)gl_display;
#elif defined(__APPLE__)
	if (caller_cgl_ctx != NULL) {
		CGLSetCurrentContext(caller_cgl_ctx);
	}
#endif

	/*
	 * #868: the repaint loop, ON by default (DXR_WEAVE_REPAINT=0 disables),
	 * matching D3D11/D3D12/VK.
	 *
	 * Started HERE, after the compositor's context has been released back to
	 * the caller just above — the loop makes c->hglrc current on its own
	 * thread, and a WGL context cannot be current on two threads at once.
	 */
	{
		/*
		 * Default ON (DXR_WEAVE_REPAINT=0 disables), matching D3D11/D3D12/VK.
		 *
		 * GL was opt-in while the #885 black band/zone stood unexplained. Root
		 * cause found + fixed (2026-08-08): swapchain creation's context claim
		 * raced this very repaint thread — see gl_compositor_create_swapchain.
		 * With the race closed, 8/8 automated launch verifications + hardware
		 * eyeball pass; the old eliminated-suspects list lives in #885.
		 */
		// #1252: settings chain (env > per-user > machine) — the Control
		// Panel's Compatibility mode turns this off. Same parse as before.
		char rp_buf[64];
		const char *e = u_setting_get_raw("DXR_WEAVE_REPAINT", rp_buf, sizeof(rp_buf), NULL);
		c->repaint.enabled = (e != NULL && e[0] == '0') ? 0 : 1;
		const char *fe = getenv("DXR_WEAVE_REPAINT_FORCE");
		c->repaint.force = (fe != NULL && fe[0] == '1') ? 1 : 0;
		if (c->repaint.force == 1) {
			U_LOG_W("#868: DXR_WEAVE_REPAINT_FORCE=1 — repainting every refresh regardless "
			        "of app rate. Correctness probe; it WILL cost frame rate.");
		}
#ifdef __APPLE__
		/*
		 * #1947: never repaint on the APP's own GL context.
		 *
		 * A handle app that binds an NSOpenGLView hands us that view, and
		 * comp_gl_window_macos_setup_external adopts the view's openGLContext
		 * — the same CGL context the app renders with. The app thread uses it
		 * freely between its xr* calls (RenderScene runs between xrBeginFrame
		 * and xrEndFrame, outside c->mutex and outside app_frame_in_progress,
		 * which only spans xrEndFrame), so a repaint replaying on it from this
		 * thread drives one GLDContextRec from two threads at once. Measured:
		 * SIGSEGV in GLRResourceList::addResource under the repaint's
		 * glBlitFramebuffer while the main thread was in RenderScene's
		 * flushContext, ~1 launch in 5. No lock the runtime takes can cover
		 * the app's own GL calls, so the replay is off for this configuration;
		 * the app's frames weave and present exactly as before. Private
		 * contexts (own window, plain NSView, offscreen texture) keep it.
		 */
		if (c->repaint.enabled == 1 && comp_gl_window_macos_context_is_app_owned(c->macos_window)) {
			c->repaint.enabled = 0;
			U_LOG_W("#868/#1947: weave repaint OFF — the compositor presents on the app's own "
			        "NSOpenGLView context, which only the app thread may use");
		}
#endif
		if (c->repaint.enabled == 1) {
			os_thread_helper_start(&c->repaint_thread, gl_repaint_thread, c);
		}
	}

	U_LOG_W("Native OpenGL compositor created: %ux%u", width, height);

	return XRT_SUCCESS;
}

void
comp_gl_compositor_set_mode_fill_views(struct xrt_compositor *xc, uint32_t max_views)
{
	if (xc == NULL) {
		return;
	}
	gl_comp(xc)->mode_fill_views = max_views;
}
