// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "spacewarp_codec.h"
#include <optional>
#include <openxr/openxr.h>

namespace wivrn::flow
{
struct frame
{
	uint64_t id = 0;
	std::array<XrPosef, 2> pose{};
	std::array<XrFovf, 2> fov{};
	bool squashed = false;
	bool alpha = false;
	uint64_t epoch = 0;
	int64_t app_display_time_ns = 0;
	int64_t predicted_display_time_ns = 0;
	// Snapshot at capture time. Jobs can finish after a refresh-rate change.
	int flow_size = 0;
	float budget_ms = 0;
};

struct depth
{
	uint64_t id = 0;
	uint16_t width = 0, height = 0;
	std::array<float, 2> near_z{}, far_z{};
	uint8_t precision = 0;
	spacewarp_depth_format format{};
	uint8_t flags = 0;
	std::optional<uint64_t> reference;
	XrPosef delta{{0, 0, 0, 1}, {0, 0, 0}};
	std::vector<uint16_t> codes;
};

struct vector2
{
	float x, y;
};

enum class decision : uint8_t
{
	invalid,
	stationary,
	flat,
	mismatch,
	uncertain,
	keep
};

struct sample
{
	vector2 total, camera, residual; // Vulkan NDC, Y down, before headset debug scaling
	float uncertainty;               // log of mixture-weighted Laplace scale, not a calibrated probability
	decision status;
	bool valid() const
	{
		return status != decision::invalid;
	}
	vector2 filtered() const
	{
		return status == decision::keep ? residual : vector2{};
	}
};

bool matches(const frame & cur, const frame & prev, const depth & d);
void analyze(const frame & cur, const frame & prev, const depth & d, int eye, std::span<const float> prediction, std::span<sample> output, bool uncertainty = true);
struct counts
{
	unsigned valid = 0, moving = 0, flat = 0, mismatch = 0, uncertain = 0;
	unsigned kept() const
	{
		return moving - flat - mismatch - uncertain;
	}
};
struct filter_params
{
	bool enabled = true;
	float dead_zone_px = 0.5f;    // minimum deadzone in model pixels
	float rel_dead_zone = 0.05f;  // relative deadzone fraction of |camera_px|
	float max_uncertainty = 0.0f; // <= 0 disables uncertainty gate
};
// RGB planes in model coordinates. Always retain the raw residual for diagnostics.
counts filter(std::span<sample> samples, std::span<const float> current, std::span<const float> previous, const filter_params & params);
counts filter(std::span<sample> samples, std::span<const float> current, std::span<const float> previous, bool enabled);

struct quantize_params
{
	int grid_div = 2;      // 1 = full SxS, 2 = (S/2)x(S/2)
	float step_px = 0.25f; // quantization step in model pixels
};
struct quantize_result
{
	uint16_t width = 0;
	uint16_t height = 0;
	float step_px = 0.25f;
	uint32_t nonzero_cells = 0;
	uint32_t total_cells = 0;
	float max_abs_px = 0.f;
	float mean_nonzero_px = 0.f;
};
// Quantizes kept residual vectors into int8 [eye][y][x][dx, dy] (model NDC, Y down).
// Returns nonzero_cells == 0 without resizing out when all cells are zero.
quantize_result quantize_residual(std::span<const sample> stereo_samples, int size, const quantize_params & params, std::vector<int8_t> & out);

struct turn_bin
{
	unsigned count = 0;
	float median_camera_px = 0;
	float median_total_px = 0;
	float median_residual_px = 0;
	float median_scale_ratio = 0; // dot(total, camera) / dot(camera, camera)
	float median_perp_px = 0;
};
struct turn_metrics
{
	unsigned valid_count = 0;
	unsigned cam_gt_3px = 0;
	unsigned raw_moving_3px = 0;
	unsigned raw_opposite_3px = 0;  // cos(residual, camera) < -0.8
	unsigned kept_moving_3px = 0;
	unsigned kept_opposite_3px = 0; // cos(residual, camera) < -0.8
	turn_bin over_3px{};
	// Speed bins for |camera_px|: [1,3), [3,8), [8,16), [16,inf)
	std::array<turn_bin, 4> bins{};
};
turn_metrics summarize_turn(std::span<const sample> samples, int size);
} // namespace wivrn::flow
