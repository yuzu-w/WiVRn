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

// Stage 2 multiview real-depth XR_FB_space_warp fragment shader.
// Includes precomputed depth decoding, optional controller-pose 3D depth-gated hand
// motion vectors, and Stage 4b.2 residual optical flow.
// Never executed on frame_skip frames (stream_spacewarp uses pipeline_const instead).
#version 450
#extension GL_EXT_multiview : require

struct eye_params_t
{
	mat4 prev_clip_from_cur_view;
	vec4 cur_tan_lr_tb; // (tan(L), tan(R), tan(U), tan(D))
	// Real-depth modes: (out_near_z, out_far_z, enc_near_z, enc_far_z)
	vec4 depth_params;
	// Precomputed constants:
	//   x = log2(enc_far_z / enc_near_z) / 65535.0
	//   y = out_far_z / (out_far_z - out_near_z)
	//   z = (out_far_z * out_near_z) / (out_far_z - out_near_z)
	//   w = max(out_near_z, min_depth_m)
	vec4 depth_precomp;
	// Per-hand 2D UV AABB [u_min, v_min, u_max, v_max]; invalid hand has (2, 2, -1, -1)
	vec4 hand_uv_aabb[2];
	// Current eye view space -> hand grip local space
	mat4 cur_hand_from_cur_view[2];
	// Current eye view space -> prev frame Vulkan clip space via hand rigid motion
	mat4 prev_clip_from_cur_view_hand[2];
};

layout(std140, set = 0, binding = 0) uniform frame_ubo_t
{
	eye_params_t eyes[2];
	vec4 mv_scale;             // (scale_x, scale_y, scale_z, 0.0)
	vec4 tex_params;           // (depth_w, depth_h, res_uv_scale_x, res_uv_scale_y)
	vec4 residual_and_hand_xy; // (res_scale_x, res_scale_y, hand_center_x, hand_center_y)
	vec4 hand_inv_r2_and_cz;   // (inv_rx2, inv_ry2, inv_rz2, hand_center_z)
	uvec4 control;             // (depth_mode, flags, hand_mask, reserved)
} ubo;

// 2 layers (eye 0, eye 1) of full-range 16-bit codes (VK_FORMAT_R16_UINT), nearest only
layout(set = 0, binding = 1) uniform usampler2DArray depth_rx;

// Stage 4b.2 residual (non camera) motion, R8G8_SNORM, one texel per 8x8 luma block, bilinear
layout(set = 0, binding = 2) uniform sampler2DArray residual;

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outMotionVector;

void main()
{
	const int view_index = gl_ViewIndex;
	const eye_params_t eye = ubo.eyes[view_index];
	const uint depth_mode = ubo.control.x;

	// Nearest texel, never filter depth
	const vec2 depth_sz = ubo.tex_params.xy;
	const ivec2 max_coord = ivec2(depth_sz) - ivec2(1);
	const ivec2 texel = clamp(ivec2(inUV * depth_sz), ivec2(0), max_coord);
	const float code = float(texelFetch(depth_rx, ivec3(texel, view_index), 0).r);

	// Positive linear view-space depth in meters
	float d;
	if (depth_mode == 1u)
	{
		// d16_log_depth: d = enc_zn * 2^(code * log2(enc_zf / enc_zn) / 65535)
		d = eye.depth_params.z * exp2(code * eye.depth_precomp.x);
	}
	else
	{
		// d16_unorm_standard: forward Standard-Z in [0, 1] (0 = near, 1 = far)
		const float enc_zn = eye.depth_params.z;
		const float enc_zf = eye.depth_params.w;
		const float raw = code * (1.0 / 65535.0);
		d = (enc_zn * enc_zf) / max(enc_zf - raw * (enc_zf - enc_zn), 1e-6);
	}

	// Clamp close pixels away from the swapchain near plane so ASW never shows black
	d = clamp(d, eye.depth_precomp.w, eye.depth_params.y);

	// Standard-Z depth for the swapchain planes: (zf * (d - zn)) / (d * (zf - zn)) = a - b / d
	const float z_ndc_cur = clamp(eye.depth_precomp.y - eye.depth_precomp.z / d, 0.0, 1.0);
	gl_FragDepth = z_ndc_cur;

	// Reconstruct current eye-space position (right-handed, -Z forward)
	const vec2 tan_xy = vec2(
	        mix(eye.cur_tan_lr_tb.x, eye.cur_tan_lr_tb.y, inUV.x),
	        mix(eye.cur_tan_lr_tb.z, eye.cur_tan_lr_tb.w, inUV.y));
	const vec4 cur_view_pos = vec4(tan_xy * d, -d, 1.0);

	const vec4 prev_clip = eye.prev_clip_from_cur_view * cur_view_pos;
	if (prev_clip.w <= 1e-4)
	{
		outMotionVector = vec4(0.0);
		return;
	}

	const vec3 cur_ndc = vec3(inUV * 2.0 - 1.0, z_ndc_cur);
	vec3 mv = cur_ndc - (prev_clip.xyz / prev_clip.w);

	// Controller-pose-driven 3D depth-gated hand motion vectors.
	// Fast coherent 2D UV AABB early-out skips >90% of pixels.
	float hand_w = 0.0;
	if (ubo.control.z != 0u)
	{
		const bool in_h0 = ((ubo.control.z & 1u) != 0u) &&
		                   all(greaterThanEqual(inUV, eye.hand_uv_aabb[0].xy)) &&
		                   all(lessThanEqual(inUV, eye.hand_uv_aabb[0].zw));
		const bool in_h1 = ((ubo.control.z & 2u) != 0u) &&
		                   all(greaterThanEqual(inUV, eye.hand_uv_aabb[1].xy)) &&
		                   all(lessThanEqual(inUV, eye.hand_uv_aabb[1].zw));
		if (in_h0 || in_h1)
		{
			const vec3 inv_r2 = ubo.hand_inv_r2_and_cz.xyz;
			const vec3 h_center = vec3(ubo.residual_and_hand_xy.zw, ubo.hand_inv_r2_and_cz.w);
			float best_d2 = 1.0;
			int best_h = -1;

			if (in_h0)
			{
				const vec3 p_h = (eye.cur_hand_from_cur_view[0] * cur_view_pos).xyz - h_center;
				const float d2 = dot(p_h * p_h, inv_r2);
				if (d2 < best_d2)
				{
					best_d2 = d2;
					best_h = 0;
				}
			}
			if (in_h1)
			{
				const vec3 p_h = (eye.cur_hand_from_cur_view[1] * cur_view_pos).xyz - h_center;
				const float d2 = dot(p_h * p_h, inv_r2);
				if (d2 < best_d2)
				{
					best_d2 = d2;
					best_h = 1;
				}
			}

			if (best_h >= 0)
			{
				const vec4 prev_clip_h = eye.prev_clip_from_cur_view_hand[best_h] * cur_view_pos;
				if (prev_clip_h.w > 1e-4)
				{
					// Core r <= 0.75 (d2 <= 0.5625) gets full rigid controller MV; smooth transition at wrist/rim
					hand_w = smoothstep(1.0, 0.5625, best_d2);
					const vec3 mv_hand = cur_ndc - (prev_clip_h.xyz / prev_clip_h.w);
					mv = mix(mv, mv_hand, hand_w);
				}
			}
		}
	}

	// Stage 4b.2 residual motion (attenuated where analytic hand MV is applied)
	const vec2 residual_scale = ubo.residual_and_hand_xy.xy;
	if (residual_scale != vec2(0.0))
	{
		const vec2 tc = inUV * ubo.tex_params.zw;
		mv.xy += texture(residual, vec3(tc, float(view_index))).xy * residual_scale * (1.0 - hand_w);
	}

	outMotionVector = vec4(mv * ubo.mv_scale.xyz, 0.0);
}
