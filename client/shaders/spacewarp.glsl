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
#version 450

layout(push_constant) uniform pc_t
{
	mat4 prev_clip_from_cur_view;
	vec4 cur_tan_lr_tb; // (tan(L), tan(R), tan(U), tan(D))
	vec4 depth_params;  // (near_z, far_z, const_depth_m, log2(far_z / near_z))
	vec4 mv_scale;      // (scale_x, scale_y, scale_z, const_ndc_z)
	uint packed;        // view_index | depth_mode << 8 | flags << 16 (flags bit 0 = frame_skip)
	uint reserved0;     // used by spacewarp_depth.frag.glsl
	uint reserved1;
	uint reserved2;
} pc;

#ifdef VERT_SHADER

layout(location = 0) out vec2 outUV;

void main()
{
	// Vertex-less fullscreen triangle covering Vulkan NDC [-1, 1] x [-1, 1]
	// Vertex 0: uv=(0,0) -> (-1,-1) [top-left / angleUp]
	// Vertex 1: uv=(2,0) -> (+3,-1)
	// Vertex 2: uv=(0,2) -> (-1,+3)
	vec2 uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
	outUV = uv;
	// Stage 1 writes uniform Standard-Z depth via fixed-function rasterizer
	// (no gl_FragDepth -> preserves Adreno UBWC depth compression).
	// Stage 2 passes pc.mv_scale.w = 0.0 and overrides depth in fragment shader.
	gl_Position = vec4(uv * 2.0 - 1.0, pc.mv_scale.w, 1.0);
}

#endif

#ifdef FRAG_SHADER

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outMotionVector;

void main()
{
	if (((pc.packed >> 16) & 1u) != 0u)
	{
		outMotionVector = vec4(0.0);
		return;
	}

	float d = clamp(pc.depth_params.z, pc.depth_params.x, pc.depth_params.y);
	float z_ndc_cur = pc.mv_scale.w;

	// Reconstruct current eye-space position (right-handed, -Z forward)
	// inUV.x: 0 = left (tan(angleLeft))  -> 1 = right (tan(angleRight))
	// inUV.y: 0 = top  (tan(angleUp))    -> 1 = bottom (tan(angleDown))
	vec2 tan_xy = vec2(
	        mix(pc.cur_tan_lr_tb.x, pc.cur_tan_lr_tb.y, inUV.x),
	        mix(pc.cur_tan_lr_tb.z, pc.cur_tan_lr_tb.w, inUV.y));
	vec4 cur_view_pos = vec4(tan_xy * d, -d, 1.0);

	// Reproject into previous frame's Vulkan clip space
	vec4 prev_clip = pc.prev_clip_from_cur_view * cur_view_pos;
	if (prev_clip.w <= 1e-4)
	{
		outMotionVector = vec4(0.0);
		return;
	}

	vec3 cur_ndc = vec3(inUV * 2.0 - 1.0, z_ndc_cur);
	vec3 prev_ndc = prev_clip.xyz / prev_clip.w;
	vec3 mv = (cur_ndc - prev_ndc) * pc.mv_scale.xyz;

	outMotionVector = vec4(mv, 0.0);
}

#endif
