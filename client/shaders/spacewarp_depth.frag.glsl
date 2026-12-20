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

// Stage 2 real-depth XR_FB_space_warp fragment shader.
// Used with the Stage 1 vertex shader (spacewarp.vert), which must be given
// pc.mv_scale.w == 0.0 so the fullscreen triangle is never depth-clipped before
// gl_FragDepth is written here.
#version 450

layout(push_constant) uniform pc_t
{
	mat4 prev_clip_from_cur_view;
	vec4 cur_tan_lr_tb; // (tan(L), tan(R), tan(U), tan(D))
	// Real-depth modes: (out_near_z, out_far_z, enc_near_z, enc_far_z)
	//  out_*: planes of the OpenXR depth swapchain / XrCompositionLayerSpaceWarpInfoFB
	//  enc_*: planes the server used to quantize the depth map
	vec4 depth_params;
	vec4 mv_scale;      // (scale_x, scale_y, scale_z, 0.0)
	uint packed;         // view_index | depth_mode << 8 | flags << 16
	                     //   view_index: array layer of depth_rx / residual
	                     //   depth_mode: 1 = d16_log_depth, 2 = d16_unorm_standard
	                     //   flags: bit 0 = frame_skip
	uint min_depth_bits; // float: real depth closer than this (m) is treated as this far
	uint residual_scale; // packHalf2x16: NDC per residual SNORM unit (x, y), 0 = no residual
	uint luma_size;      // residual luma image width | height << 16
} pc;

// 2 layers (eye 0, eye 1) of full-range 16-bit codes (VK_FORMAT_R16_UINT), nearest only
layout(set = 0, binding = 0) uniform usampler2DArray depth_rx;

// Stage 4b.2 residual (non camera) motion, R8G8_SNORM, one texel per 8x8 luma block, bilinear
layout(set = 0, binding = 1) uniform sampler2DArray residual;

layout(location = 0) in vec2 inUV;
layout(location = 0) out vec4 outMotionVector;

void main()
{
	const uint view_index = pc.packed & 0xffu;
	const uint depth_mode = (pc.packed >> 8) & 0xffu;
	const uint flags = (pc.packed >> 16) & 0xffu;

	// Nearest texel, never filter depth
	ivec2 size = textureSize(depth_rx, 0).xy;
	ivec2 texel = clamp(ivec2(inUV * vec2(size)), ivec2(0), size - 1);
	float raw = float(texelFetch(depth_rx, ivec3(texel, int(view_index)), 0).r) * (1.0 / 65535.0);

	float out_zn = pc.depth_params.x;
	float out_zf = pc.depth_params.y;
	float enc_zn = pc.depth_params.z;
	float enc_zf = pc.depth_params.w;

	// Positive linear view-space depth in meters
	float d;
	if (depth_mode == 1u)
	{
		// d16_log_depth: u = log2(z / zn) / log2(zf / zn)
		d = enc_zn * exp2(raw * log2(enc_zf / enc_zn));
	}
	else
	{
		// d16_unorm_standard: forward Standard-Z in [0, 1] (0 = near, 1 = far)
		d = (enc_zn * enc_zf) / max(enc_zf - raw * (enc_zf - enc_zn), 1e-6);
	}
	// Pixels a few cm from the eye get huge motion vectors from any head
	// motion and end up on the swapchain near plane; the runtime's ASW then
	// shows black there. Treat them as if they were at least min_depth away.
	d = clamp(d, max(out_zn, uintBitsToFloat(pc.min_depth_bits)), out_zf);

	// Standard-Z depth for the swapchain planes
	float z_ndc_cur = clamp((out_zf * (d - out_zn)) / (d * (out_zf - out_zn)), 0.0, 1.0);
	gl_FragDepth = z_ndc_cur;

	if ((flags & 1u) != 0u)
	{
		outMotionVector = vec4(0.0);
		return;
	}

	// Same reprojection as the Stage 1 constant-depth shader
	vec2 tan_xy = vec2(
	        mix(pc.cur_tan_lr_tb.x, pc.cur_tan_lr_tb.y, inUV.x),
	        mix(pc.cur_tan_lr_tb.z, pc.cur_tan_lr_tb.w, inUV.y));
	vec4 cur_view_pos = vec4(tan_xy * d, -d, 1.0);

	vec4 prev_clip = pc.prev_clip_from_cur_view * cur_view_pos;
	if (prev_clip.w <= 1e-4)
	{
		outMotionVector = vec4(0.0);
		return;
	}

	vec3 cur_ndc = vec3(inUV * 2.0 - 1.0, z_ndc_cur);
	vec3 prev_ndc = prev_clip.xyz / prev_clip.w;
	vec3 mv = cur_ndc - prev_ndc;

	// Residual cell (x, y) is centered on luma pixel (8x + 4, 8y + 4)
	const vec2 residual_scale = unpackHalf2x16(pc.residual_scale);
	if (residual_scale != vec2(0.0))
	{
		const vec2 luma = vec2(float(pc.luma_size & 0xffffu), float(pc.luma_size >> 16));
		const vec2 grid = vec2(textureSize(residual, 0).xy);
		const vec2 tc = inUV * luma / (8.0 * grid);
		mv.xy += texture(residual, vec3(tc, float(view_index))).xy * residual_scale;
	}

	outMotionVector = vec4(mv * pc.mv_scale.xyz, 0.0);
}
