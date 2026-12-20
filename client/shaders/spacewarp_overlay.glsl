/*
 * WiVRn VR streaming
 * Copyright (C) 2026  WiVRn contributors
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

// Multiview 3D overlay (OpenXR quad / cylinder) pass for XR_FB_space_warp.
// Drawn inside the same multiview RenderPass after the fullscreen background pass,
// writing exact hardware rasterizer depth (no gl_FragDepth) and head-only/overlay MV
// (unaffected by application locomotion appSpaceDeltaPose).
#version 450
#extension GL_EXT_multiview : require

struct overlay_entry_t
{
	mat4 cur_clip_from_local[2];
	mat4 prev_clip_from_local[2];
	// quad:     (width, height, 0, 0)
	// cylinder: (radius, central_angle, half_height, 0)
	vec4 geom_params;
	// x = kind (0 = quad, 1 = cylinder), y = eye_mask (bit 0 = L, bit 1 = R), z = cyl_segments, w = reserved
	uvec4 meta;
};

layout(std140, set = 0, binding = 0) uniform overlay_ubo_t
{
	vec4 mv_scale; // (scale_x, scale_y, scale_z, 0.0)
	overlay_entry_t entries[16];
} ubo;

layout(push_constant) uniform pc_t
{
	uint overlay_index;
} pc;

#ifdef VERT_SHADER

layout(location = 0) out vec4 outCurClip;
layout(location = 1) out vec4 outPrevClip;

void main()
{
	const overlay_entry_t ov = ubo.entries[pc.overlay_index];
	const int view = gl_ViewIndex;

	// Skip rendering in eyes where this overlay is not visible
	if ((ov.meta.y & (1u << uint(view))) == 0u)
	{
		gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
		outCurClip = vec4(0.0);
		outPrevClip = vec4(0.0);
		return;
	}

	// Unit quad corner table (2 CCW triangles facing +Z in OpenXR space / CCW in Vulkan Y-down)
	const vec2 quad_corners[6] = vec2[6](
	        vec2(0.0, 0.0),
	        vec2(1.0, 0.0),
	        vec2(1.0, 1.0),
	        vec2(0.0, 0.0),
	        vec2(1.0, 1.0),
	        vec2(0.0, 1.0));

	vec3 local_pos;
	if (ov.meta.x == 0u)
	{
		// OpenXR quad: x in [-w/2, +w/2], y in [-h/2, +h/2], z = 0, front face +Z
		const vec2 c = quad_corners[gl_VertexIndex % 6] - vec2(0.5);
		local_pos = vec3(c.x * ov.geom_params.x, c.y * ov.geom_params.y, 0.0);
	}
	else
	{
		// OpenXR cylinder: axis = +Y, arc centered on -Z, interior face toward origin
		const uint seg = uint(gl_VertexIndex) / 6u;
		const vec2 c = quad_corners[gl_VertexIndex % 6];
		const float inv_segs = 1.0 / float(max(ov.meta.z, 1u));
		const float s = (float(seg) + c.x) * inv_segs - 0.5;
		const float th = s * ov.geom_params.y;
		const float r = ov.geom_params.x;
		const float y = (c.y * 2.0 - 1.0) * ov.geom_params.z;
		local_pos = vec3(r * sin(th), y, -r * cos(th));
	}

	const vec4 cur_clip = ov.cur_clip_from_local[view] * vec4(local_pos, 1.0);
	const vec4 prev_clip = ov.prev_clip_from_local[view] * vec4(local_pos, 1.0);

	gl_Position = cur_clip;
	outCurClip = cur_clip;
	outPrevClip = prev_clip;
}

#endif

#ifdef FRAG_SHADER

layout(location = 0) in vec4 inCurClip;
layout(location = 1) in vec4 inPrevClip;
layout(location = 0) out vec4 outMotionVector;

void main()
{
	if (inCurClip.w <= 1e-4 || inPrevClip.w <= 1e-4)
	{
		outMotionVector = vec4(0.0);
		return;
	}

	const vec3 cur_ndc = inCurClip.xyz / inCurClip.w;
	const vec3 prev_ndc = inPrevClip.xyz / inPrevClip.w;
	const vec3 mv = (cur_ndc - prev_ndc) * ubo.mv_scale.xyz;

	outMotionVector = vec4(mv, 0.0);
}

#endif
