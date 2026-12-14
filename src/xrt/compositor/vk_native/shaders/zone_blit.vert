// Copyright 2026, DisplayXR
// SPDX-License-Identifier: BSL-1.0
//
// One vertex shader for every layer the compose pass draws.
//
//  - params.y == 0 — FULLSCREEN: the 3-vertex triangle the projection and
//    zone draws have always used. The destination rect is the viewport; the
//    push-constant src_rect maps the triangle's 0..1 uv onto the source
//    sub-rect. `mvp` is ignored, so those draws are bit-identical to before
//    quads existed.
//  - params.y == 1 — QUAD (#1581): a world-placed 1x1 quad centred on the
//    origin, scaled by the layer size in the model matrix, drawn as two
//    triangles (6 vertices) from a 4-corner table.
//  - params.y == 2 — CYLINDER (#2493): XR_KHR_composition_layer_cylinder as
//    CYLINDER_SEGMENTS strips of two triangles (6 * CYLINDER_SEGMENTS
//    vertices, no VBO) on a UNIT-radius arc; the model matrix carries the
//    radius as a uniform scale. params.z = centralAngle, params.w =
//    aspectRatio. The arc is centred on model -Z, u = 0 at -X, and its height
//    is centralAngle / aspectRatio radii (the spec's width / height ratio), the
//    same surface as shaders/layer_cylinder.vert. CYLINDER_SEGMENTS must equal
//    VK_CYLINDER_SEGMENTS in comp_vk_native_renderer.c (the draw's vertex
//    count).
//
// ONE Y negation here, and it is NOT the two Metal needs. `pos.y = -pos.y`
// (quad-local, before the model matrix) pairs the texture's TOP row with the
// quad's TOP edge in OpenXR's +Y-up quad space — the same flip
// shaders/layer_quad.vert has. Metal additionally flips clip Y because its
// NDC +y is the TOP of the framebuffer; Vulkan's NDC +y is the BOTTOM, which
// is precisely the convention math_matrix_4x4_projection_vulkan_infinite_reverse
// is built for, so there is NO second flip on this backend.
//
// Do not "unify" that with the Metal shader by copying its clip flip across:
// the pair (projection helper, clip flip) has to change together or not at
// all. Vulkan helper + clip flip would mirror every quad about the tile's
// horizontal centre line — silently, because a quad near the view axis barely
// moves.

#version 450

layout(push_constant) uniform ComposeParams {
	mat4 mvp;         // quad only; ignored on the fullscreen path
	vec4 src_rect;    // x, y, w, h — normalized source-texture coordinates
	vec4 params;      // x = array slice (fragment), y = 0 fullscreen / 1 quad / 2 cylinder;
	                  // zw = cylinder centralAngle, aspectRatio (else reserved)
	vec4 color_scale; // XR_KHR_composition_layer_color_scale_bias (fragment)
	vec4 color_bias;  // ditto
} pc;

layout(location = 0) out vec2 out_uv;

// Two triangles over the unit square, as vertex ids 0..5.
const vec2 QUAD_CORNERS[6] = vec2[6](
	vec2(0.0, 0.0), vec2(0.0, 1.0), vec2(1.0, 0.0),
	vec2(1.0, 0.0), vec2(0.0, 1.0), vec2(1.0, 1.0)
);

// Cylinder tessellation; see the header. 128 strips put the chord's sag at
// under 0.01 % of the radius for a quarter-circle arc.
const uint CYLINDER_SEGMENTS = 128u;

void main()
{
	if (pc.params.y < 0.5) {
		// Fullscreen triangle: 3 vertices, no VBO. Unchanged.
		vec2 uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
		gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
		out_uv = pc.src_rect.xy + uv * pc.src_rect.zw;
		return;
	}

	if (pc.params.y > 1.5) {
		// Cylinder: strip `seg`, corner from the same two-triangle table.
		const uint seg = uint(gl_VertexIndex) / 6u;
		const vec2 corner = QUAD_CORNERS[gl_VertexIndex % 6];
		const vec2 uv = vec2((float(seg) + corner.x) / float(CYLINDER_SEGMENTS), corner.y);

		const float central_angle = pc.params.z;
		const float aspect_ratio = pc.params.w;
		// [0, 1] -> [-angle / 2, angle / 2]; angle 0 is straight down -Z.
		const float a = (uv.x - 0.5) * central_angle;
		// Height in radii; texture top (uv.y == 0) at +Y, as for the quad.
		const float height = aspect_ratio > 0.0 ? central_angle / aspect_ratio : 0.0;
		const vec3 pos = vec3(sin(a), (0.5 - uv.y) * height, -cos(a));

		gl_Position = pc.mvp * vec4(pos, 1.0);
		out_uv = pc.src_rect.xy + uv * pc.src_rect.zw;
		return;
	}

	vec2 uv = QUAD_CORNERS[gl_VertexIndex % 6];
	vec2 pos = uv - 0.5;
	pos.y = -pos.y; // texture top <-> quad top (+Y up)
	gl_Position = pc.mvp * vec4(pos, 0.0, 1.0);
	out_uv = pc.src_rect.xy + uv * pc.src_rect.zw;
}
