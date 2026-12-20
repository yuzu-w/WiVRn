/*
 * WiVRn VR streaming
 * Copyright (C) 2026  Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2026  Patrick Nicolas <patricknicolas@laposte.net>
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

#pragma once

#include "configuration.h"
#include "xr/space.h"
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <magic_enum_containers.hpp>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>
#include <openxr/openxr.h>

using hmd_permissions = magic_enum::containers::array<feature, const char *>;

class hmd_traits
{
public:
	// Properties have the defaults below
	// The cpp file has per-headset values
	// it is possible to override values:
	// on Android:
	//   adb setprop debug.wivrn.{property-name} {property-value}
	//   i.e. adb setprop debug.wivrn.view_locate false
	// on Linux:
	//   export WIVRN_{PROPERTY-NAME}={property-value}
	//   i.e. export WIVRN_VIEW_LOCATE=false
	std::string controller_profile = "generic-trigger-squeeze";
	std::string controller_ray_model = "assets://ray.glb";
	hmd_permissions permissions{};
	XrVersion max_openxr_api_version = XR_API_VERSION_1_1;
	uint32_t panel_width_override = 0;
	bool needs_srgb_conversion = true;
	bool view_locate = true; // can locate relative to view
	bool vk_debug_ext_allowed = true;
	bool bind_simple_controller = true;
	bool hand_interaction_grip_surface = true;
	bool pico_face_tracker = false;
	bool discard_frame = true; // can do xrBeginFrame twice to discard the first one
	bool usb_net = false;
	// Latency tuning (see scenes/stream.cpp)
	bool decoder_low_latency = false;             // MediaCodec low latency mode (no output reordering)
	bool nonblocking_gpu_query = false;           // don't wait for the GPU timestamp query used for stats
	bool late_frame_selection = false;            // select the decoded frame after xrWaitSwapchainImage
	uint32_t late_latch_safety_us = 0;            // 0 = late latch disabled, otherwise minimum safety margin
	uint32_t late_latch_compositor_margin_us = 0; // time the compositor needs between xrEndFrame and predicted display
	bool late_latch_adaptive = true;              // grow the safety margin when the runtime skips frames
	bool boost_thread_priority = false;           // raise the priority of the application, network and decoder threads
	// Application SpaceWarp (XR_FB_space_warp)
	bool spacewarp_enabled = true;                // enable XR_FB_space_warp when fps_divider > 1 and runtime supports it
	uint32_t spacewarp_mv_flip = 2;               // MV calibration bitmask: 1=negX, 2=negY, 4=negZ, 8=xy*0.5, 16=z*2.0, 32=zeroMV; default 2 (+dx, -dy, +dz) verified on Quest 3 Vulkan XR_FB_space_warp (OpenGL +Y up)
	float spacewarp_const_depth_m = 2.0f;         // Stage 1 constant depth plane distance in meters
	float spacewarp_near_z = 0.05f;               // Stage 1 depth projection near plane (m)
	float spacewarp_far_z = 1000.0f;              // Stage 1 depth projection far plane (m)
	bool spacewarp_allow_cropped_fov = false;     // allow AppSW when eye-tracked FOV cropping is active
	bool spacewarp_debug_force_skip = false;      // force XR_COMPOSITION_LAYER_SPACE_WARP_INFO_FRAME_SKIP_BIT_FB every frame
	std::unordered_map<std::string, std::string> override_shader;
	std::unordered_set<std::string> blacklisted_extensions;
	std::vector<float> extra_refresh_rates;
#ifndef NDEBUG
	bool initialized_ = false;
#endif

public:
	void init();

	const char * permission_name(feature f) const
	{
		return permissions[f];
	}

	std::string model_name() const;
	std::pair<glm::vec3, glm::quat> controller_offset(xr::spaces space) const;
	XrViewConfigurationView override_view(XrViewConfigurationView) const;

	bool is_initialized() const
	{
#ifndef NDEBUG
		return initialized_;
#else
		return true;
#endif
	}
};
