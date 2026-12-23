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
#extension GL_EXT_multiview : require

struct eye_params_t
{
	mat4 prev_clip_from_cur_view;
	vec4 cur_tan_lr_tb; // (tan(L), tan(R), tan(U), tan(D))
	// Constant mode: (out_zn, out_zf, clamped_const_d, const_ndc_z)
	// Real depth:    (out_zn, out_zf, enc_zn, enc_zf)
	vec4 depth_params;
	// Real depth precomputed constants: (enc_log_scale, z_ndc_a, z_ndc_b, min_depth_clamped)
	vec4 depth_precomp;
	vec4 hand_uv_aabb[2];
	mat4 cur_hand_from_cur_view[2];
	mat4 prev_clip_from_cur_view_hand[2];
	// Per-eye residual MV half-open texel bbox [x0, y0, x1, y1] (empty = 0,0,0,0)
	ivec4 mv_bbox;
};

layout(std140, set = 0, binding = 0) uniform frame_ubo_t
{
	eye_params_t eyes[2];
	vec4 mv_scale;           // (scale_x, scale_y, scale_z, 0.0)
	vec4 tex_and_hand_xy;    // (depth_w, depth_h, hand_center_x, hand_center_y)
	vec4 hand_inv_r2_and_cz; // (inv_rx2, inv_ry2, inv_rz2, hand_center_z)
	vec4 mv_residual_params; // (mv_w, mv_h, mv_max_abs_ndc / 32767.0, 0.0)
	uvec4 control;           // (depth_mode, flags, hand_mask, has_residual_mv)
	vec4 flow_size_and_step; // (flow_w, flow_h, ndc_step_x * scale, ndc_step_y * scale); flow_w <= 0 => off
	vec4 flow_filter_params; // (depth_rel_thresh, max_ndc, 0.0, 0.0)
} ubo;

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
	// Stage 1 / frame_skip writes uniform Standard-Z depth via fixed-function rasterizer
	// (no gl_FragDepth -> preserves Adreno Early-Z and UBWC depth compression).
	// Stage 2 real-depth sets depth_mode != 0 so vertex Z is 0.0 and spacewarp_depth.frag writes gl_FragDepth.
	float vert_z = (ubo.control.x == 0u) ? ubo.eyes[gl_ViewIndex].depth_params.w : 0.0;
	gl_Position = vec4(uv * 2.0 - 1.0, vert_z, 1.0);
}

#endif

#ifdef FRAG_SHADER

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outMotionVector;

void main()
{
	if ((ubo.control.y & 1u) != 0u)
	{
		outMotionVector = vec4(0.0);
		return;
	}

	const eye_params_t eye = ubo.eyes[gl_ViewIndex];
	float d = clamp(eye.depth_params.z, eye.depth_params.x, eye.depth_params.y);
	float z_ndc_cur = eye.depth_params.w;

	// Reconstruct current eye-space position (right-handed, -Z forward)
	// inUV.x: 0 = left (tan(angleLeft))  -> 1 = right (tan(angleRight))
	// inUV.y: 0 = top  (tan(angleUp))    -> 1 = bottom (tan(angleDown))
	vec2 tan_xy = vec2(
	        mix(eye.cur_tan_lr_tb.x, eye.cur_tan_lr_tb.y, inUV.x),
	        mix(eye.cur_tan_lr_tb.z, eye.cur_tan_lr_tb.w, inUV.y));
	vec4 cur_view_pos = vec4(tan_xy * d, -d, 1.0);

	// Reproject into previous frame's Vulkan clip space
	vec4 prev_clip = eye.prev_clip_from_cur_view * cur_view_pos;
	if (prev_clip.w <= 1e-4)
	{
		outMotionVector = vec4(0.0);
		return;
	}

	vec3 cur_ndc = vec3(inUV * 2.0 - 1.0, z_ndc_cur);
	vec3 prev_ndc = prev_clip.xyz / prev_clip.w;
	vec3 mv = (cur_ndc - prev_ndc) * ubo.mv_scale.xyz;

	outMotionVector = vec4(mv, 0.0);
}

#endif
