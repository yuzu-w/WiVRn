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
// Includes precomputed depth decoding and optional controller-pose 3D depth-gated hand
// motion vectors.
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
	// Per-eye avatar MV half-open texel bbox [x0, y0, x1, y1] (empty = 0,0,0,0)
	ivec4 mv_bbox;
};

layout(std140, set = 0, binding = 0) uniform frame_ubo_t
{
	eye_params_t eyes[2];
	vec4 mv_scale;           // (scale_x, scale_y, scale_z, 0.0)
	vec4 tex_and_hand_xy;    // (depth_w, depth_h, hand_center_x, hand_center_y)
	vec4 hand_inv_r2_and_cz; // (inv_rx2, inv_ry2, inv_rz2, hand_center_z)
	vec4 mv_residual_params; // (mv_w, mv_h, mv_max_abs_ndc / 32767.0, edge fill)
	uvec4 control;           // (depth_mode, flags, hand_mask, avatar mode: 0 off, 1 residual, 2 absolute)
	vec4 flow_size_and_step; // (flow_w, flow_h, ndc_step_x * scale, ndc_step_y * scale); flow_w <= 0 => off
	vec4 flow_filter_params; // (depth_rel_thresh, max_ndc, 0.0, 0.0)
} ubo;

// 2 layers (eye 0, eye 1) of full-range 16-bit codes (VK_FORMAT_R16_UINT), nearest only
layout(set = 0, binding = 1) uniform usampler2DArray depth_rx;
// 2 layers (eye 0, eye 1) of sparse quantized avatar NDC MV (VK_FORMAT_R16G16_SINT), nearest only.
// Sentinel: (0,0) = non-avatar/static, (-32768,-32768) = avatar pixel with exact 0 motion in the selected mode.
layout(set = 0, binding = 2) uniform isampler2DArray mv_residual_rx;
// 2 layers (eye 0, eye 1) of Stage 3 quantized residual optical flow (VK_FORMAT_R8G8_SINT), nearest only.
layout(set = 0, binding = 3) uniform isampler2DArray flow_rx;

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outMotionVector;

// Linear metres before near-plane clamping. Both encodings use the same edge gate.
float depth_m(vec2 uv, int view_index)
{
	const eye_params_t eye = ubo.eyes[view_index];
	const uint depth_mode = ubo.control.x;
	// Nearest texel, never filter depth
	const vec2 depth_sz = ubo.tex_and_hand_xy.xy;
	const ivec2 max_coord = ivec2(depth_sz) - ivec2(1);
	const ivec2 texel = clamp(ivec2(uv * depth_sz), ivec2(0), max_coord);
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
	return d;
}

// Only the original half-open box was uploaded. Outside it the image is undefined.
ivec2 avatar_at(ivec2 t, ivec4 box, int view_index)
{
	if (any(lessThan(t, box.xy)) || any(greaterThanEqual(t, box.zw)))
		return ivec2(0);
	return texelFetch(mv_residual_rx, ivec3(t, view_index), 0).rg;
}

ivec2 avatar_sample(ivec4 box, float center_depth, int view_index)
{
	const vec2 size = ubo.mv_residual_params.xy;
	const ivec2 t = clamp(ivec2(inUV * size), ivec2(0), ivec2(size) - 1);
	ivec2 q = avatar_at(t, box, view_index);
	if (q != ivec2(0) || ubo.mv_residual_params.w == 0.0 ||
	    any(greaterThanEqual(box.xy, box.zw)) ||
	    any(lessThan(t, box.xy - 1)) || any(greaterThanEqual(t, box.zw + 1)))
		return q;

	// Sample only original neighbours, including the valid zero-motion sentinel.
	const ivec2 offsets[4] = ivec2[4](ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));
	float best = max(0.03, 0.08 * center_depth);
	for (int i = 0; i < 4; ++i)
	{
		const ivec2 n = t + offsets[i];
		const ivec2 candidate = avatar_at(n, box, view_index);
		if (candidate == ivec2(0))
			continue;
		const float delta = abs(depth_m((vec2(n) + 0.5) / size, view_index) - center_depth);
		if (delta <= best)
		{
			best = delta;
			q = candidate;
		}
	}
	return q;
}

// 2x2 depth-guided bilinear upsampling of quantized Stage 3 residual optical flow.
vec2 flow_sample(float center_depth, int view_index)
{
	const vec2 flow_sz = ubo.flow_size_and_step.xy;
	if (flow_sz.x <= 0.0)
		return vec2(0.0);

	const ivec2 max_c = ivec2(flow_sz) - ivec2(1);
	const vec2 fpos = inUV * flow_sz - 0.5;
	const ivec2 base = ivec2(floor(fpos));
	const vec2 frac = clamp(fpos - vec2(base), 0.0, 1.0);
	const ivec2 c[4] = ivec2[4](
	        clamp(base, ivec2(0), max_c),
	        clamp(base + ivec2(1, 0), ivec2(0), max_c),
	        clamp(base + ivec2(0, 1), ivec2(0), max_c),
	        clamp(base + ivec2(1, 1), ivec2(0), max_c));
	const float sw[4] = float[4](
	        (1.0 - frac.x) * (1.0 - frac.y),
	        frac.x * (1.0 - frac.y),
	        (1.0 - frac.x) * frac.y,
	        frac.x * frac.y);

	const ivec2 q[4] = ivec2[4](
	        texelFetch(flow_rx, ivec3(c[0], view_index), 0).rg,
	        texelFetch(flow_rx, ivec3(c[1], view_index), 0).rg,
	        texelFetch(flow_rx, ivec3(c[2], view_index), 0).rg,
	        texelFetch(flow_rx, ivec3(c[3], view_index), 0).rg);

	// Fast path skips all 4 depth fetches on stationary regions.
	if (q[0] == ivec2(0) && q[1] == ivec2(0) && q[2] == ivec2(0) && q[3] == ivec2(0))
		return vec2(0.0);

	const float depth_thresh = ubo.flow_filter_params.x;
	vec2 acc = vec2(0.0);
	float w_sum = 0.0;
	for (int i = 0; i < 4; ++i)
	{
		float w = sw[i];
		if (depth_thresh > 0.0)
		{
			const float d_c = depth_m((vec2(c[i]) + 0.5) / flow_sz, view_index);
			const float tol = max(0.04, depth_thresh * min(center_depth, d_c));
			const float dd = abs(d_c - center_depth);
			if (dd > tol)
				continue;
			w *= (1.0 - 0.5 * (dd / tol));
		}
		// Keep stationary same-depth neighbors in w_sum to prevent motion dilation.
		acc += vec2(q[i]) * w;
		w_sum += w;
	}
	if (w_sum <= 1e-5)
		return vec2(0.0);

	vec2 res = (acc / w_sum) * ubo.flow_size_and_step.zw;
	const float max_ndc = ubo.flow_filter_params.y;
	if (max_ndc > 0.0)
	{
		const float len2 = dot(res, res);
		if (len2 > max_ndc * max_ndc)
			res *= max_ndc * inversesqrt(len2);
	}
	return res;
}

void main()
{
	const int view_index = gl_ViewIndex;
	const eye_params_t eye = ubo.eyes[view_index];
	const float raw_depth = depth_m(inUV, view_index);

	// Clamp close pixels away from the swapchain near plane so ASW never shows black
	const float d = clamp(raw_depth, eye.depth_precomp.w, eye.depth_params.y);

	// Standard-Z depth for the swapchain planes: (zf * (d - zn)) / (d * (zf - zn)) = a - b / d
	const float z_ndc_cur = clamp(eye.depth_precomp.y - eye.depth_precomp.z / d, 0.0, 1.0);
	gl_FragDepth = z_ndc_cur;

	// Absolute motion does not depend on the static previous clip position.
	const ivec2 q = ubo.control.w != 0u ? avatar_sample(eye.mv_bbox, raw_depth, view_index) : ivec2(0);
	const bool is_avatar_mv = q != ivec2(0);
	const vec2 motion = q == ivec2(-32768) ? vec2(0.0) : vec2(q) * ubo.mv_residual_params.z;
	if (is_avatar_mv && ubo.control.w == 2u)
	{
		// WVD1 only carries XY. Assume constant eye depth for the avatar.
		outMotionVector = vec4(motion * ubo.mv_scale.xy, 0.0, 0.0);
		return;
	}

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

	if (is_avatar_mv)
		mv.xy += motion;
	else
		mv.xy += flow_sample(raw_depth, view_index);

	// Controller-pose-driven 3D depth-gated hand motion vectors (skipped where exact avatar MV applies).
	// Fast coherent 2D UV AABB early-out skips >90% of pixels.
	if (ubo.control.z != 0u && !is_avatar_mv)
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
			const vec3 h_center = vec3(ubo.tex_and_hand_xy.zw, ubo.hand_inv_r2_and_cz.w);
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
					const float hand_w = smoothstep(1.0, 0.5625, best_d2);
					const vec3 mv_hand = cur_ndc - (prev_clip_h.xyz / prev_clip_h.w);
					mv = mix(mv, mv_hand, hand_w);
				}
			}
		}
	}

	outMotionVector = vec4(mv * ubo.mv_scale.xyz, 0.0);
}
