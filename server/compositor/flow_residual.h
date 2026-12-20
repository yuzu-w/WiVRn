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

// Stage 4b.2 CPU side (docs/spacewarp/11-stage4b-residual-optical-flow-design.md §3.3):
// residual = optical flow - camera flow, the camera flow being computed from the same depth and
// poses as the headset's MV shader (client/scenes/stream_spacewarp.cpp,
// client/shaders/spacewarp_depth.frag.glsl). Free of Vulkan / Monado so it can be unit tested.

#pragma once

#include "spacewarp_codec.h"

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <span>
#include <vector>

namespace wivrn
{

struct flow_pose
{
	std::array<double, 4> orientation{0, 0, 0, 1}; // x, y, z, w
	std::array<double, 3> position{0, 0, 0};
};

struct flow_fov
{
	// Radians, OpenXR convention (left/down negative)
	double left = -1, right = 1, up = 1, down = -1;
};

// A quad or cylinder layer composited over the application (WayVR panels...). Block matching on
// their text and thin borders is unreliable and the residual there distorts them, so cells
// covered by an overlay get no residual.
struct flow_overlay
{
	enum class kind : uint8_t
	{
		quad,
		cylinder,
	};
	kind type = kind::quad;
	bool view_space = false; // pose relative to the eye instead of the view poses' space
	uint8_t eyes = 3;        // visibility bitmask: 1 = left, 2 = right
	flow_pose pose;
	float width = 0, height = 0;                            // quad
	float radius = 0, central_angle = 0, aspect_ratio = 1; // cylinder
};

// One stereo depth map exactly as sent to the headset
struct flow_depth_frame
{
	uint64_t frame_idx = 0;
	bool valid = false; // false: discontinuity-only / no depth for this frame
	uint16_t width = 0;
	uint16_t height = 0;
	std::array<float, 2> near_z{};
	std::array<float, 2> far_z{};
	spacewarp_depth_format format = spacewarp_depth_format::d16_log_depth;
	uint8_t precision_bits = 0;
	std::vector<uint16_t> codes; // planar stereo precision_bits codes, eye 0 then eye 1
};

// Thread safe: the depth sender thread pushes, the residual worker waits
class flow_depth_cache
{
public:
	static constexpr size_t capacity = 6;

	void push(std::shared_ptr<const flow_depth_frame> frame);

	// Returns the depth of frame_idx, waiting at most timeout for it. Returns nullptr if it does
	// not arrive in time or a newer frame arrived first.
	std::shared_ptr<const flow_depth_frame> wait(uint64_t frame_idx, std::chrono::steady_clock::duration timeout);

	void clear();

private:
	std::mutex mutex;
	std::condition_variable cv;
	std::deque<std::shared_ptr<const flow_depth_frame>> frames;
};

struct flow_residual_params
{
	// Residuals (after projection) shorter than this are noise of the integer block matching
	float dead_zone_px = 1.5f;
	// Quantization step, luma pixels; residuals over 127 steps on an axis are rejected
	float step_px = 2.0f;
	// Same floor as the headset (debug.wivrn.spacewarp_min_depth_m)
	float min_depth_m = 0.1f;
	// Non zero cells need at least this many non zero neighbours (of 8)
	int min_neighbours = 2;
	// Cells within this many cells of an overlay also get no residual (bilinear spread on the headset)
	int overlay_margin = 1;
	// Verification against the images (needs flow_residual_input::luma): a residual is kept only
	// if the previous image, displaced by camera motion + residual, matches the current one
	// better than with the camera motion alone: SAD below verify_ratio times the camera SAD,
	// and lower by at least verify_gain grey levels per pixel. Catches block matching errors
	// on text and repeated patterns, and lost tracking in fast turns.
	bool verify = true;
	float verify_ratio = 0.85f;
	float verify_gain = 1.0f;
	// Cells verified per eye, largest residuals first (bounds the CPU time); the others are
	// kept only if at least unverified_min_px long
	int verify_max_cells = 20000;
	float unverified_min_px = 3.0f;
	// Residuals of at least large_px need large_neighbours of the 8 neighbours within 30% of
	// them (0: off)
	float large_px = 20.0f;
	int large_neighbours = 3;
};

struct flow_residual_input
{
	uint32_t luma_width = 0; // per eye
	uint32_t luma_height = 0;
	uint32_t grid_width = 0; // flow grid per eye (8x8 blocks)
	uint32_t grid_height = 0;
	// [grid_height][grid_width][2] int16, luma pixels, pos_prev = pos_cur + v
	std::array<const int16_t *, 2> flow{};
	// [grid_height][grid_width] packed int8 (pxx, pxy, pyy, 0) / 127, or nullptr for identity
	std::array<const uint32_t *, 2> projection{};
	std::array<flow_pose, 2> cur_pose, prev_pose;
	std::array<flow_fov, 2> cur_fov, prev_fov;
	const flow_depth_frame * depth = nullptr;
	std::span<const flow_overlay> overlays;
	// Luma at mip luma_shift (each pixel covers 2^shift luma pixels), [eye], row major, or
	// nullptr: no verification
	std::array<const uint8_t *, 2> cur_luma{}, prev_luma{};
	uint32_t luma_mip_width = 0, luma_mip_height = 0;
	uint32_t luma_shift = 2;
};

struct flow_residual_stats
{
	size_t cells = 0;
	size_t nonzero = 0;
	size_t rejected = 0; // over the quantization range or behind the previous camera
	size_t isolated = 0;
	size_t overlay = 0; // cells cleared because they are covered by an overlay
	size_t verified = 0;   // checked against the images and kept
	size_t unverified = 0; // checked and dropped, or over the cap and short
	size_t over_cap = 0;   // over the verification cap and kept
	size_t outliers = 0;   // large residuals without agreeing neighbours
	double sum_abs_px = 0; // over non zero cells
};

// Writes int8 [eye][grid_height][grid_width][x, y] into out (see spacewarp_flow_codec.h),
// in units of step_px luma pixels. Returns false if the input is unusable (out is then empty).
bool compute_flow_residual(const flow_residual_input & in,
                           const flow_residual_params & params,
                           std::vector<int8_t> & out,
                           flow_residual_stats & stats);

// Marks the grid cells of one eye covered by an overlay (1) in mask ([grid_height][grid_width]).
// Returns the number of covered cells. Exposed for tests.
size_t flow_overlay_mask(std::span<const flow_overlay> overlays,
                         int eye,
                         const flow_pose & eye_pose,
                         const flow_fov & eye_fov,
                         uint32_t luma_width,
                         uint32_t luma_height,
                         uint32_t grid_width,
                         uint32_t grid_height,
                         std::vector<uint8_t> & mask);

// Camera flow (cur_ndc - prev_ndc, x and y) of one point at depth d (meters), as the headset
// computes it. Returns false when the point is behind the previous camera. Exposed for tests.
bool flow_camera_motion(const flow_pose & cur_pose,
                        const flow_pose & prev_pose,
                        const flow_fov & cur_fov,
                        const flow_fov & prev_fov,
                        double u,
                        double v,
                        double d,
                        double & mx,
                        double & my);

} // namespace wivrn
