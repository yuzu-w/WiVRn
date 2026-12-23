/*
 * WiVRn VR streaming
 * Copyright (C) 2022  Guillaume Meunier <guillaume.meunier@centraliens.net>
 * Copyright (C) 2022  Patrick Nicolas <patricknicolas@laposte.net>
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
#include "constants.h"
#include "xr/body_tracker.h"
#include "xr/face_tracker.h"
#include "xr/fb_face_tracker2.h"
#include "xr/space.h"
#include "xr/system.h"
#include <glm/gtc/matrix_access.hpp>
#include <glm/gtc/quaternion.hpp>
#include <magic_enum.hpp>
#include <openxr/openxr.h>
#define GLM_FORCE_RADIANS

#include "stream.h"

#include "application.h"
#include "audio/audio.h"
#include "boost/pfr/core.hpp"
#include "decoder/shard_accumulator.h"
#include "inplace_vector.hpp"
#include "spdlog/spdlog.h"
#include "utils/env.h"
#include "utils/i18n.h"
#include "utils/named_thread.h"
#include "utils/ranges.h"
#include "wivrn_packets.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <ctime>
#include <mutex>
#include <ranges>
#include <thread>
#include <vulkan/vulkan_raii.hpp>

#include "wivrn_config.h"
#if WIVRN_FEATURE_RENDERDOC
#include "vk/renderdoc.h"
#endif

using namespace wivrn;
using namespace beman::inplace_vector;

// clang-format off
static const std::unordered_map<std::string, device_id> device_ids = {
	{"/user/hand/left/input/dpad_up/click",       device_id::DPAD_UP_CLICK},
	{"/user/hand/left/input/dpad_up/touch",       device_id::DPAD_UP_TOUCH},
	{"/user/hand/left/input/dpad_left/click",     device_id::DPAD_LEFT_CLICK},
	{"/user/hand/left/input/dpad_left/touch",     device_id::DPAD_LEFT_TOUCH},
	{"/user/hand/left/input/dpad_down/click",     device_id::LEFT_X_CLICK},
	{"/user/hand/left/input/dpad_down/touch",     device_id::LEFT_X_TOUCH},
	{"/user/hand/left/input/dpad_right/click",    device_id::LEFT_Y_CLICK},
	{"/user/hand/left/input/dpad_right/touch",    device_id::LEFT_Y_TOUCH},
	{"/user/hand/left/input/x/click",             device_id::LEFT_X_CLICK},
	{"/user/hand/left/input/x/touch",             device_id::LEFT_X_TOUCH},
	{"/user/hand/left/input/y/click",             device_id::LEFT_Y_CLICK},
	{"/user/hand/left/input/y/touch",             device_id::LEFT_Y_TOUCH},
	{"/user/hand/left/input/view/click",          device_id::LEFT_MENU_CLICK},
	{"/user/hand/left/input/view/touch",          device_id::LEFT_MENU_TOUCH},
	{"/user/hand/left/input/menu/click",          device_id::LEFT_MENU_CLICK},
	{"/user/hand/left/input/menu/touch",          device_id::LEFT_MENU_TOUCH},
	{"/user/hand/left/input/system/click",        device_id::LEFT_SYSTEM_CLICK},
	{"/user/hand/left/input/system/touch",        device_id::LEFT_SYSTEM_TOUCH},
	{"/user/hand/left/input/bumper/click",        device_id::LEFT_BUMPER_CLICK},
	{"/user/hand/left/input/bumper/touch",        device_id::LEFT_BUMPER_TOUCH},
	{"/user/hand/left/input/squeeze/click",       device_id::LEFT_SQUEEZE_CLICK},
	{"/user/hand/left/input/squeeze/force",       device_id::LEFT_SQUEEZE_FORCE},
	{"/user/hand/left/input/squeeze/touch",       device_id::LEFT_SQUEEZE_TOUCH},
	{"/user/hand/left/input/squeeze/value",       device_id::LEFT_SQUEEZE_VALUE},
	{"/user/hand/left/input/trigger/value",       device_id::LEFT_TRIGGER_VALUE},
	{"/user/hand/left/input/trigger/click",       device_id::LEFT_TRIGGER_CLICK},
	{"/user/hand/left/input/trigger/touch",       device_id::LEFT_TRIGGER_TOUCH},
	{"/user/hand/left/input/trigger/proximity",   device_id::LEFT_TRIGGER_PROXIMITY},
	{"/user/hand/left/input/trigger/proximity_fb",device_id::LEFT_TRIGGER_PROXIMITY},
	{"/user/hand/left/input/trigger/proximity_meta",device_id::LEFT_TRIGGER_PROXIMITY},
	{"/user/hand/left/input/trigger/curl_fb",     device_id::LEFT_TRIGGER_CURL},
	{"/user/hand/left/input/trigger/curl_meta",   device_id::LEFT_TRIGGER_CURL},
	{"/user/hand/left/input/trigger_curl/value",  device_id::LEFT_TRIGGER_CURL},
	{"/user/hand/left/input/trigger/slide_fb",    device_id::LEFT_TRIGGER_SLIDE},
	{"/user/hand/left/input/trigger/slide_meta",  device_id::LEFT_TRIGGER_SLIDE},
	{"/user/hand/left/input/trigger_slide/value", device_id::LEFT_TRIGGER_SLIDE},
	{"/user/hand/left/input/trigger/force",       device_id::LEFT_TRIGGER_FORCE},
	{"/user/hand/left/input/thumbstick",          device_id::LEFT_THUMBSTICK_X},
	{"/user/hand/left/input/thumbstick/click",    device_id::LEFT_THUMBSTICK_CLICK},
	{"/user/hand/left/input/thumbstick/touch",    device_id::LEFT_THUMBSTICK_TOUCH},
	{"/user/hand/left/input/thumbrest/touch",     device_id::LEFT_THUMBREST_TOUCH},
	{"/user/hand/left/input/thumbrest/force",     device_id::LEFT_THUMBREST_FORCE},
	{"/user/hand/left/input/thumb_resting_surfaces/proximity",device_id::LEFT_THUMB_PROXIMITY},
	{"/user/hand/left/input/thumb_meta/proximity_meta",device_id::LEFT_THUMB_PROXIMITY},
	{"/user/hand/left/input/trackpad",            device_id::LEFT_TRACKPAD_X},
	{"/user/hand/left/input/trackpad/click",      device_id::LEFT_TRACKPAD_CLICK},
	{"/user/hand/left/input/trackpad/touch",      device_id::LEFT_TRACKPAD_TOUCH},
	{"/user/hand/left/input/trackpad/force",      device_id::LEFT_TRACKPAD_FORCE},
	{"/user/hand/left/input/stylus/force",        device_id::LEFT_STYLUS_FORCE},
	{"/user/hand/left/input/stylus_fb/force",     device_id::LEFT_STYLUS_FORCE},

	{"/user/hand/right/input/a/click",             device_id::A_CLICK},
	{"/user/hand/right/input/a/touch",             device_id::A_TOUCH},
	{"/user/hand/right/input/b/click",             device_id::B_CLICK},
	{"/user/hand/right/input/b/touch",             device_id::B_TOUCH},
	{"/user/hand/right/input/x/click",             device_id::RIGHT_X_CLICK},
	{"/user/hand/right/input/x/touch",             device_id::RIGHT_X_TOUCH},
	{"/user/hand/right/input/y/click",             device_id::RIGHT_Y_CLICK},
	{"/user/hand/right/input/y/touch",             device_id::RIGHT_Y_TOUCH},
	{"/user/hand/right/input/menu/click",          device_id::RIGHT_MENU_CLICK},
	{"/user/hand/right/input/menu/touch",          device_id::RIGHT_MENU_TOUCH},
	{"/user/hand/right/input/system/click",        device_id::RIGHT_SYSTEM_CLICK},
	{"/user/hand/right/input/system/touch",        device_id::RIGHT_SYSTEM_TOUCH},
	{"/user/hand/right/input/bumper/click",        device_id::RIGHT_BUMPER_CLICK},
	{"/user/hand/right/input/bumper/touch",        device_id::RIGHT_BUMPER_TOUCH},
	{"/user/hand/right/input/squeeze/click",       device_id::RIGHT_SQUEEZE_CLICK},
	{"/user/hand/right/input/squeeze/force",       device_id::RIGHT_SQUEEZE_FORCE},
	{"/user/hand/right/input/squeeze/touch",       device_id::RIGHT_SQUEEZE_TOUCH},
	{"/user/hand/right/input/squeeze/value",       device_id::RIGHT_SQUEEZE_VALUE},
	{"/user/hand/right/input/trigger/value",       device_id::RIGHT_TRIGGER_VALUE},
	{"/user/hand/right/input/trigger/click",       device_id::RIGHT_TRIGGER_CLICK},
	{"/user/hand/right/input/trigger/touch",       device_id::RIGHT_TRIGGER_TOUCH},
	{"/user/hand/right/input/trigger/proximity",   device_id::RIGHT_TRIGGER_PROXIMITY},
	{"/user/hand/right/input/trigger/proximity_fb",device_id::RIGHT_TRIGGER_PROXIMITY},
	{"/user/hand/right/input/trigger/proximity_meta",device_id::RIGHT_TRIGGER_PROXIMITY},
	{"/user/hand/right/input/trigger/curl_fb",     device_id::RIGHT_TRIGGER_CURL},
	{"/user/hand/right/input/trigger/curl_meta",   device_id::RIGHT_TRIGGER_CURL},
	{"/user/hand/right/input/trigger_curl/value",  device_id::RIGHT_TRIGGER_CURL},
	{"/user/hand/right/input/trigger/slide_fb",    device_id::RIGHT_TRIGGER_SLIDE},
	{"/user/hand/right/input/trigger/slide_meta",  device_id::RIGHT_TRIGGER_SLIDE},
	{"/user/hand/right/input/trigger_slide/value", device_id::RIGHT_TRIGGER_SLIDE},
	{"/user/hand/right/input/trigger/force",       device_id::RIGHT_TRIGGER_FORCE},
	{"/user/hand/right/input/thumbstick",          device_id::RIGHT_THUMBSTICK_X},
	{"/user/hand/right/input/thumbstick/click",    device_id::RIGHT_THUMBSTICK_CLICK},
	{"/user/hand/right/input/thumbstick/touch",    device_id::RIGHT_THUMBSTICK_TOUCH},
	{"/user/hand/right/input/thumbrest/touch",     device_id::RIGHT_THUMBREST_TOUCH},
	{"/user/hand/right/input/thumbrest/force",     device_id::RIGHT_THUMBREST_FORCE},
	{"/user/hand/right/input/thumb_resting_surfaces/proximity",device_id::RIGHT_THUMB_PROXIMITY},
	{"/user/hand/right/input/thumb_meta/proximity_meta",device_id::RIGHT_THUMB_PROXIMITY},
	{"/user/hand/right/input/trackpad",            device_id::RIGHT_TRACKPAD_X},
	{"/user/hand/right/input/trackpad/click",      device_id::RIGHT_TRACKPAD_CLICK},
	{"/user/hand/right/input/trackpad/touch",      device_id::RIGHT_TRACKPAD_TOUCH},
	{"/user/hand/right/input/trackpad/force",      device_id::RIGHT_TRACKPAD_FORCE},
	{"/user/hand/right/input/stylus/force",        device_id::RIGHT_STYLUS_FORCE},
	{"/user/hand/right/input/stylus_fb/force",     device_id::RIGHT_STYLUS_FORCE},

	// XR_EXT_hand_interaction
	{"/user/hand/left/input/pinch_ext/value",      device_id::LEFT_PINCH_VALUE},
	{"/user/hand/left/input/pinch_ext/ready_ext",  device_id::LEFT_PINCH_READY},
	{"/user/hand/left/input/aim_activate_ext/value",device_id::LEFT_AIM_ACTIVATE_VALUE},
	{"/user/hand/left/input/aim_activate_ext/ready_ext",device_id::LEFT_AIM_ACTIVATE_READY},
	{"/user/hand/left/input/grasp_ext/value",      device_id::LEFT_GRASP_VALUE},
	{"/user/hand/left/input/grasp_ext/ready_ext",  device_id::LEFT_GRASP_READY},

	{"/user/hand/right/input/pinch_ext/value",      device_id::RIGHT_PINCH_VALUE},
	{"/user/hand/right/input/pinch_ext/ready_ext",  device_id::RIGHT_PINCH_READY},
	{"/user/hand/right/input/aim_activate_ext/value",device_id::RIGHT_AIM_ACTIVATE_VALUE},
	{"/user/hand/right/input/aim_activate_ext/ready_ext",device_id::RIGHT_AIM_ACTIVATE_READY},
	{"/user/hand/right/input/grasp_ext/value",      device_id::RIGHT_GRASP_VALUE},
	{"/user/hand/right/input/grasp_ext/ready_ext",  device_id::RIGHT_GRASP_READY},

	{"/user/gamepad/input/menu/click",             device_id::GAMEPAD_MENU_CLICK},
	{"/user/gamepad/input/view/click",             device_id::GAMEPAD_VIEW_CLICK},
	{"/user/gamepad/input/a/click",                device_id::GAMEPAD_A_CLICK},
	{"/user/gamepad/input/b/click",                device_id::GAMEPAD_B_CLICK},
	{"/user/gamepad/input/x/click",                device_id::GAMEPAD_X_CLICK},
	{"/user/gamepad/input/y/click",                device_id::GAMEPAD_Y_CLICK},
	{"/user/gamepad/input/dpad_down/click",        device_id::GAMEPAD_DPAD_DOWN_CLICK},
	{"/user/gamepad/input/dpad_right/click",       device_id::GAMEPAD_DPAD_RIGHT_CLICK},
	{"/user/gamepad/input/dpad_up/click",          device_id::GAMEPAD_DPAD_UP_CLICK},
	{"/user/gamepad/input/dpad_left/click",        device_id::GAMEPAD_DPAD_LEFT_CLICK},
	{"/user/gamepad/input/shoulder_left/click",    device_id::GAMEPAD_SHOULDER_LEFT_CLICK},
	{"/user/gamepad/input/shoulder_right/click",   device_id::GAMEPAD_SHOULDER_RIGHT_CLICK},
	{"/user/gamepad/input/thumbstick_left/click",  device_id::GAMEPAD_THUMBSTICK_LEFT_CLICK},
	{"/user/gamepad/input/thumbstick_right/click", device_id::GAMEPAD_THUMBSTICK_RIGHT_CLICK},
	{"/user/gamepad/input/trigger_left/value",     device_id::GAMEPAD_TRIGGER_LEFT_VALUE},
	{"/user/gamepad/input/trigger_right/value",    device_id::GAMEPAD_TRIGGER_RIGHT_VALUE},
	{"/user/gamepad/input/thumbstick_left/x",      device_id::GAMEPAD_THUMBSTICK_LEFT_X},
	{"/user/gamepad/input/thumbstick_left/y",      device_id::GAMEPAD_THUMBSTICK_LEFT_Y},
	{"/user/gamepad/input/thumbstick_right/x",     device_id::GAMEPAD_THUMBSTICK_RIGHT_X},
	{"/user/gamepad/input/thumbstick_right/y",     device_id::GAMEPAD_THUMBSTICK_RIGHT_Y},
};
// clang-format on

static const std::array supported_color_formats = {
        vk::Format::eR8G8B8A8Srgb,
        vk::Format::eB8G8R8A8Srgb,
};

static const std::array supported_depth_formats{
        vk::Format::eD32Sfloat,
        vk::Format::eX8D24UnormPack32,
};

scenes::stream::stream(std::string server_name, scene & parent_scene) :
        scene_impl<stream>(supported_color_formats, supported_depth_formats, parent_scene),
        apps{*this, std::move(server_name)},
        foveation_center{instance, system, session, device, commandpool, queue, swapchain_format}
{
	const auto & view = system.stereo_view();
	width = view.recommendedImageRectWidth;
	height = view.recommendedImageRectHeight;
}

static from_headset::visibility_mask_changed::masks get_visibility_mask(xr::instance & inst, xr::session & session, int view)
{
	assert(inst.has_extension(XR_KHR_VISIBILITY_MASK_EXTENSION_NAME));
	static auto xrGetVisibilityMaskKHR = inst.get_proc<PFN_xrGetVisibilityMaskKHR>("xrGetVisibilityMaskKHR");

	from_headset::visibility_mask_changed::masks res{};
	for (auto [type, mask]: utils::enumerate(res))
	{
		XrVisibilityMaskKHR xr_mask{
		        .type = XR_TYPE_VISIBILITY_MASK_KHR,
		};
		CHECK_XR(xrGetVisibilityMaskKHR(session, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, view, XrVisibilityMaskTypeKHR(type + 1), &xr_mask));
		mask.vertices.resize(xr_mask.vertexCountOutput);
		mask.indices.resize(xr_mask.indexCountOutput);
		xr_mask = {
		        .type = XR_TYPE_VISIBILITY_MASK_KHR,
		        .vertexCapacityInput = uint32_t(mask.vertices.size()),
		        .vertices = mask.vertices.data(),
		        .indexCapacityInput = uint32_t(mask.indices.size()),
		        .indices = mask.indices.data(),
		};
		CHECK_XR(xrGetVisibilityMaskKHR(session, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, view, XrVisibilityMaskTypeKHR(type + 1), &xr_mask));
		mask.vertices.resize(xr_mask.vertexCountOutput);
		mask.indices.resize(xr_mask.indexCountOutput);
	}
	return res;
}

std::shared_ptr<scenes::stream> scenes::stream::create(std::unique_ptr<wivrn_session> network_session, float guessed_fps, std::string server_name, scene & parent_scene)
{
	std::shared_ptr<stream> self{new stream{std::move(server_name), parent_scene}};
	self->network_session = std::move(network_session);

	self->network_session->send_control([&]() {
		from_headset::headset_info_packet info{
		        .language = application::get_messages_info().language,
		        .country = application::get_messages_info().country,
		        .variant = application::get_messages_info().variant,
		};

		const auto & config = application::get_config();

		{
			auto view = self->system.stereo_view();
			view = application::get_hmd_traits().override_view(view);

			info.render_eye_width = view.recommendedImageRectWidth * config.resolution_scale;
			info.render_eye_height = view.recommendedImageRectHeight * config.resolution_scale;
		}

		{
			auto scale = config.get_stream_scale();
			info.stream_eye_width = info.render_eye_width * scale;
			info.stream_eye_height = info.render_eye_height * scale;
		}

		if (self->instance.has_extension(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME))
		{
			info.available_refresh_rates = self->session.get_refresh_rates();
			info.settings.preferred_refresh_rate = config.preferred_refresh_rate;
			info.settings.minimum_refresh_rate = config.minimum_refresh_rate.value_or(0);
		}
		info.settings.fps_divider = config.fps_divider;

		if (info.available_refresh_rates.empty())
		{
			spdlog::warn("Unable to detect refresh rates");
			info.available_refresh_rates = {guessed_fps};
			info.settings.preferred_refresh_rate = guessed_fps;
		}

		info.settings.bitrate_bps = config.bitrate_bps;
		info.settings.mirror_gamepad = config.forward_gamepad;
		info.settings.enabled_body_parts = config.body_part_mask;

		info.battery_status = self->instance.has_extension(XR_EXT_INTERACTION_PROFILE_BATTERY_STATE_DISPLAY_EXTENSION_NAME);
		info.hand_tracking = config.check_feature(feature::hand_tracking);
		info.eye_gaze = config.check_feature(feature::eye_gaze);

		if (self->instance.has_extension(XR_EXT_USER_PRESENCE_EXTENSION_NAME))
		{
			info.user_presence = self->system.user_presence_properties().supportsUserPresence;
		}

		if (config.check_feature(feature::face_tracking))
		{
			switch (self->system.face_tracker_supported())
			{
				case xr::face_tracker_type::none:
					info.face_tracking = from_headset::face_type::none;
					break;
				case xr::face_tracker_type::android:
					info.face_tracking = from_headset::face_type::android;
					break;
				case xr::face_tracker_type::fb:
				case xr::face_tracker_type::pico:
					info.face_tracking = from_headset::face_type::fb2;
					break;
				case xr::face_tracker_type::htc:
					info.face_tracking = from_headset::face_type::htc;
					break;
			}
		}

		if (config.check_feature(feature::body_tracking))
		{
			switch (self->system.body_tracker_supported())
			{
				case xr::body_tracker_type::none:
					info.body_tracking = from_headset::body_type::none;
					break;
				case xr::body_tracker_type::fb:
					info.body_tracking = from_headset::body_type::fb;
					break;
				case xr::body_tracker_type::meta:
					info.body_tracking = from_headset::body_type::meta;
					break;
				case xr::body_tracker_type::pico:
					info.body_tracking = from_headset::body_type::bd;
					break;
				case xr::body_tracker_type::htc:
					info.body_tracking = from_headset::body_type::htc;
					info.num_generic_trackers = application::get_generic_trackers().size();
					break;
			}
		}

		info.palm_pose = application::space(xr::spaces::palm_left) or application::space(xr::spaces::palm_right);
		info.passthrough = self->system.passthrough_supported() != xr::passthrough_type::none;
		info.system_name = std::string(self->system.properties().systemName);

		// Application SpaceWarp: the server only streams depth (Stage 2) when this is set
		if (self->system.space_warp_supported() and application::get_hmd_traits().spacewarp_enabled)
		{
			const XrExtent2Di sw_extent = self->system.space_warp_recommended_extent();
			if (sw_extent.width > 0 and sw_extent.height > 0)
			{
				info.space_warp = from_headset::headset_info_packet::space_warp_description{
				        .width = uint16_t(std::min<int32_t>(sw_extent.width, wivrn::spacewarp_max_depth_dim)),
				        .height = uint16_t(std::min<int32_t>(sw_extent.height, wivrn::spacewarp_max_depth_dim)),
				};
				// Must exist before the network thread starts
				self->depth_receiver = std::make_unique<wivrn::spacewarp_depth_receiver>();
				self->flow_receiver = std::make_unique<wivrn::spacewarp_flow_receiver>();
				spdlog::info("Advertising XR_FB_space_warp to the server: {}x{}", info.space_warp->width, info.space_warp->height);
			}
		}

		audio::get_audio_description(info);
		if (not(config.check_feature(feature::microphone)))
			info.microphone = {};

		if (config.codec)
		{
			const bool supports_10bit = decoder::supports_10bit(*config.codec);
			info.supported_codecs = {{.codec = *config.codec, .supports_10bit = supports_10bit}};
			switch (*config.codec)
			{
				case h264:
				case raw:
					break;
				case h265:
				case av1:
					info.bit_depth = supports_10bit ? config.bit_depth : 8;
			}
		}
		else
		{
			info.supported_codecs = decoder::supported_codecs();
		}

		return info;
	}());

	self->network_session->send_control(from_headset::session_state_changed{
	        .state = application::get_session_state(),
	});
	self->network_session->send_control(from_headset::stream_tab_changed{
	        .tab = self->gui_status,
	});

	if (self->instance.has_extension(XR_KHR_VISIBILITY_MASK_EXTENSION_NAME))
	{
		for (uint8_t view = 0; view < view_count; ++view)
		{
			try
			{
				self->network_session->send_control(from_headset::visibility_mask_changed{
				        .data = get_visibility_mask(self->instance, self->session, view),
				        .view_index = view});
			}
			catch (std::exception & e)
			{
				spdlog::warn("Failed to get visibility mask: ", e.what());
			}
		}
	}

	if (application::get_hmd_traits().boost_thread_priority)
		self->network_thread = utils::named_thread("network_thread", -19, &stream::process_packets, self.get());
	else
		self->network_thread = utils::named_thread("network_thread", &stream::process_packets, self.get());

	self->command_buffer = std::move(self->device.allocateCommandBuffers({
	        .commandPool = *self->commandpool,
	        .level = vk::CommandBufferLevel::ePrimary,
	        .commandBufferCount = 1,
	})[0]);

	self->fence = self->device.createFence({.flags = vk::FenceCreateFlagBits::eSignaled});

	// Look up the XrActions for haptics
	for (auto [id, path, output]: {
	             std::tuple(device_id::LEFT_CONTROLLER_HAPTIC, "/user/hand/left", "/output/haptic"),
	             std::tuple(device_id::RIGHT_CONTROLLER_HAPTIC, "/user/hand/right", "/output/haptic"),

	             std::tuple(device_id::LEFT_TRIGGER_HAPTIC, "/user/hand/left", "/output/haptic_trigger"),
	             std::tuple(device_id::RIGHT_TRIGGER_HAPTIC, "/user/hand/right", "/output/haptic_trigger"),
	             std::tuple(device_id::LEFT_TRIGGER_HAPTIC, "/user/hand/left", "/output/haptic_trigger_fb"),
	             std::tuple(device_id::RIGHT_TRIGGER_HAPTIC, "/user/hand/right", "/output/haptic_trigger_fb"),

	             std::tuple(device_id::LEFT_THUMB_HAPTIC, "/user/hand/left", "/output/haptic_thumb"),
	             std::tuple(device_id::RIGHT_THUMB_HAPTIC, "/user/hand/right", "/output/haptic_thumb"),
	             std::tuple(device_id::LEFT_THUMB_HAPTIC, "/user/hand/left", "/output/haptic_thumb_fb"),
	             std::tuple(device_id::RIGHT_THUMB_HAPTIC, "/user/hand/right", "/output/haptic_thumb_fb"),

	             std::tuple(device_id::GAMEPAD_HAPTIC_LEFT, "/user/gamepad", "/output/haptic_left"),
	             std::tuple(device_id::GAMEPAD_HAPTIC_RIGHT, "/user/gamepad", "/output/haptic_right"),
	             std::tuple(device_id::GAMEPAD_HAPTIC_LEFT_TRIGGER, "/user/gamepad", "/output/haptic_left_trigger"),
	             std::tuple(device_id::GAMEPAD_HAPTIC_RIGHT_TRIGGER, "/user/gamepad", "/output/haptic_right_trigger")})
	{
		if (auto action = application::get_action(std::string(path) + output); action.first)
		{
			self->haptics_actions.emplace(id, haptics_action{
			                                          .action = action.first,
			                                          .path = self->instance.string_to_path(path),
			                                  });
		}
	}

	// Look up the XrActions for input
	for (const auto & [action, action_type, name]: application::inputs())
	{
		auto it = device_ids.find(name);

		if (it == device_ids.end())
			continue;

		self->input_actions.emplace_back(it->second, action, action_type);
	}

	spdlog::info("Using format {}", vk::to_string(self->swapchain_format));

	self->query_pool = vk::raii::QueryPool(
	        self->device,
	        vk::QueryPoolCreateInfo{
	                .queryType = vk::QueryType::eTimestamp,
	                .queryCount = size_gpu_timestamps,
	        });

	self->wifi = application::get_wifi_lock().get_wifi_lock();

	return self;
}

void scenes::stream::on_focused()
{
	reset_late_latch();
	if (instance.has_extension(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME))
		panel_refresh_rate = session.get_current_refresh_rate();
	last_display_time = 0;
	last_should_render = false;
	runtime_half_rate_streak = 0;
	last_runtime_throttled = false;
	spacewarp_gpu_boost_active = false;
	{
		std::unique_lock lock(frames_mutex);
		last_displayed_frame_index.reset();
	}
	sync_fps_divider();

	gui_status_last_change = instance.now();

	const auto & profile = application::get_hmd_traits().controller_profile;
	input.emplace(
	        *this,
	        "assets://controllers/" + profile + "/profile.json",
	        layer_controllers,
	        layer_rays,
	        get_action("left_trigger").first,
	        get_action("right_trigger").first);

	spdlog::info("Loaded input profile {}", input->id);

	for (auto i: {xr::spaces::aim_left, xr::spaces::aim_right, xr::spaces::grip_left, xr::spaces::grip_right})
	{
		auto [p, q] = input->offset[i] = application::get_hmd_traits().controller_offset(i);

		auto rot = glm::degrees(glm::eulerAngles(q));
		spdlog::info("Initializing offset of space {} to ({}, {}, {}) mm, ({}, {}, {})°",
		             magic_enum::enum_name(i),
		             1000 * p.x,
		             1000 * p.y,
		             1000 * p.z,
		             rot.x,
		             rot.y,
		             rot.z);
	}

	std::array imgui_inputs{
	        imgui_context::controller{
	                .aim = get_action_space("left_aim"),
	                .offset = input->offset[xr::spaces::aim_left],
	                .trigger = get_action("left_trigger").first,
	                .squeeze = get_action("left_squeeze").first,
	                .scroll = get_action("left_scroll").first,
	                .haptic_output = get_action("left_haptic").first,
	        },
	        imgui_context::controller{
	                .aim = get_action_space("right_aim"),
	                .offset = input->offset[xr::spaces::aim_right],
	                .trigger = get_action("right_trigger").first,
	                .squeeze = get_action("right_squeeze").first,
	                .scroll = get_action("right_scroll").first,
	                .haptic_output = get_action("right_haptic").first,
	        },
	};

	xr::swapchain swapchain_imgui(
	        instance,
	        session,
	        device,
	        swapchain_format,
	        3600,
	        1200);

	std::vector<imgui_context::viewport> vps{
	        {
	                // Main window
	                .space = xr::spaces::world,
	                // Position and orientation are set at each frame
	                .size = {1.2, 0.6666},
	                .vp_origin = {0, 0},
	                .vp_size = {1800, 1000},
	        },
	        {
	                .space = xr::spaces::world,
	                .size = {1.2, 0.1333},
	                .vp_origin = {0, 1000},
	                .vp_size = {1800, 200},
	                .tooltip_viewport = true,
	        },
	        {
	                // popup window for combos and modals, tracks the main panel each frame at the same pixel density
	                .space = xr::spaces::world,
	                .size = {1.2, 0.6666},
	                .vp_origin = {1800, 0},
	                .vp_size = {1800, 1000},
	        },
	};

	imgui_ctx.emplace(physical_device,
	                  device,
	                  queue_family_index,
	                  queue,
	                  imgui_inputs,
	                  std::move(swapchain_imgui),
	                  std::move(vps),
	                  image_cache);

	// match the lobby's seasonal wordmark logo
	{
		auto t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
		auto tm = std::localtime(&t);
		switch (tm->tm_mon)
		{
			case 5:
				wivrn_logo = imgui_ctx->load_texture("assets://wivrn-pride.ktx2");
				break;
			case 11:
				wivrn_logo = imgui_ctx->load_texture("assets://wivrn-christmas.ktx2");
				break;
			default:
				wivrn_logo = imgui_ctx->load_texture("assets://wivrn.ktx2");
				break;
		}
	}

	plots_toggle = get_action("plots_toggle").first;
	menu_chord.a = get_action("menu_toggle_1").first;
	menu_chord.b = get_action("menu_toggle_2").first;
	gamepad_chord.a = get_action("gamepad_mode_1").first;
	gamepad_chord.b = get_action("gamepad_mode_2").first;
	recenter_left = get_action("recenter_left").first;
	recenter_right = get_action("recenter_right").first;
	gui_distance_left = get_action("gui_distance_left").first;
	gui_distance_right = get_action("gui_distance_right").first;
	settings_adjust = get_action("settings_adjust").first;
	foveation_distance = get_action("foveation_distance").first;
	foveation_ok = get_action("foveation_ok").first;
	foveation_cancel = get_action("foveation_cancel").first;

	if (application::get_config().high_power_mode)
	{
		session.set_performance_level(XR_PERF_SETTINGS_DOMAIN_CPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
		session.set_performance_level(XR_PERF_SETTINGS_DOMAIN_GPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT);
	}
	else
	{
		session.set_performance_level(XR_PERF_SETTINGS_DOMAIN_CPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT);
		session.set_performance_level(XR_PERF_SETTINGS_DOMAIN_GPU_EXT, XR_PERF_SETTINGS_LEVEL_SUSTAINED_LOW_EXT);
	}
}

void scenes::stream::on_unfocused()
{
	renderer->wait_idle(); // Must be before the scene data because the renderer uses its descriptor sets;
	world.clear();
	input.reset();
	left_hand.reset();
	right_hand.reset();
	apps.reset();

	imgui_ctx.reset();
	update_spacewarp_gpu_boost(false);
	spacewarp.reset();
	spacewarp_discontinuity = true;
}

scenes::stream::~stream()
{
	update_spacewarp_gpu_boost(false);
	exit();

	if (tracking_thread && tracking_thread->joinable())
		tracking_thread->join();

	if (network_thread.joinable())
		network_thread.join();
}

void scenes::stream::operator()(to_headset::spacewarp_data_shard && shard)
{
	// Network thread: reassembly only, decompression happens on the receiver's worker thread
	if (depth_receiver)
		depth_receiver->push_shard(std::move(shard));
}

void scenes::stream::operator()(to_headset::spacewarp_flow_shard && shard)
{
	// Network thread: reassembly only, decompression happens on the receiver's worker thread
	if (flow_receiver)
		flow_receiver->push_shard(std::move(shard));
}

void scenes::stream::push_blit_handle(shard_accumulator * decoder, std::shared_ptr<shard_accumulator::blit_handle> handle)
{
	assert(handle);
	if (!application::is_visible())
		return;

	{
		std::shared_lock lock(decoder_mutex);
		std::unique_lock frame_lock(frames_mutex);
		auto stream = handle->feedback.stream_index;
		if (stream < decoders.size())
		{
			if (decoder != decoders[stream].decoder.get())
				return;
			handle->feedback.received_from_decoder = instance.now();
			std::swap(handle, decoders[stream].latest_frames[handle->feedback.frame_index % decoders[stream].latest_frames.size()]);
		}

		if (state_ != state::streaming and not(decoders[0].empty() or decoders[1].empty()))
		{
			set_state(state::streaming);
			spdlog::info("Stream scene ready at t={}", instance.now());
		}
	}

	if (handle and not handle->feedback.blitted)
	{
		send_feedback(handle->feedback);
	}
}

bool scenes::stream::accumulator_images::empty() const
{
	for (const auto & frame: latest_frames)
	{
		if (frame)
			return false;
	}
	return true;
}

std::array<std::shared_ptr<shard_accumulator::blit_handle>, 3> scenes::stream::common_frame(XrTime display_time)
{
	if (decoders.empty())
		return {};
	std::unique_lock lock(frames_mutex);
	inplace_vector<shard_accumulator::blit_handle *, decoder_count> common_frames;
	const bool alpha = decoders[0].latest_frames[0] and decoders[0].latest_frames[0]->view_info.alpha;
	for (size_t i = 0; i < view_count + alpha; ++i)
	{
		if (i == 0)
		{
			for (const auto & h: decoders[i].latest_frames)
				if (h)
					common_frames.push_back(h.get());
		}
		else
		{
			// clang-format off
			erase_if(common_frames,
				[this, i](auto & left)
				{
					return std::ranges::none_of(
						decoders[i].latest_frames,
						[&left](auto & right)
						{
							return right and left->feedback.frame_index == right->feedback.frame_index;
						});
				});
			// clang-format on
		}
	}
	std::array<std::shared_ptr<shard_accumulator::blit_handle>, decoder_count> result;
	if (not common_frames.empty())
	{
		auto pick_closest = [display_time](auto begin, auto end) {
			return std::min_element(begin,
			                        end,
			                        [display_time](auto a, auto b) {
				                        const auto da = a ? std::abs(a->view_info.display_time - display_time) : std::numeric_limits<XrTime>::max();
				                        const auto db = b ? std::abs(b->view_info.display_time - display_time) : std::numeric_limits<XrTime>::max();
				                        return da < db;
			                        });
		};

		shard_accumulator::blit_handle * chosen = nullptr;
		if (active_fps_divider > 1)
		{
			// In half-rate AppSW mode, prefer fresh undisplayed frames strictly newer than the last
			// displayed frame so half-period phase jitter never re-selects frame N while N+1 is ready
			// (which otherwise triggers a repeat + index-gap pair of FRAME_SKIPs).
			inplace_vector<shard_accumulator::blit_handle *, image_buffer_size> fresh;
			if (last_displayed_frame_index)
			{
				for (auto * f: common_frames)
				{
					if (f and f->feedback.times_displayed == 0 and f->feedback.frame_index > *last_displayed_frame_index)
						fresh.push_back(f);
				}
				// Handle stream restart / backward frame_index jump
				if (fresh.empty() and std::ranges::all_of(common_frames, [this](auto * f) {
					    return f and f->feedback.frame_index + 16 < *last_displayed_frame_index;
				    }))
				{
					for (auto * f: common_frames)
					{
						if (f and f->feedback.times_displayed == 0)
							fresh.push_back(f);
					}
				}
			}
			else
			{
				for (auto * f: common_frames)
				{
					if (f and f->feedback.times_displayed == 0)
						fresh.push_back(f);
				}
			}

			if (not fresh.empty())
				chosen = *pick_closest(fresh.begin(), fresh.end());
		}

		if (not chosen)
			chosen = *pick_closest(common_frames.begin(), common_frames.end());

		assert(chosen);
		auto frame_index = chosen->feedback.frame_index;
		for (auto [i, decoder]: utils::enumerate(decoders))
		{
			if (alpha or i < view_count)
				result[i] = decoder.frame(frame_index);
		}
	}
	else
	{
		spdlog::warn("Failed to find a common frame for all decoders, dumping available frames per decoder");
		for (const auto & decoder: decoders)
		{
			std::string frames;
			for (const auto & frame: decoder.latest_frames)
			{
				if (frame)
					frames += " " + std::to_string(frame->feedback.frame_index);
				else
					frames += " -";
			}
			spdlog::warn(frames);
		}

		for (auto [i, decoder]: utils::enumerate(decoders))
		{
			if (alpha or i < view_count)
			{
				auto min = std::ranges::min_element(decoder.latest_frames,
				                                    std::ranges::less{},
				                                    [display_time](auto frame) {
					                                    if (not frame)
						                                    return std::numeric_limits<XrTime>::max();
					                                    return std::abs(frame->view_info.display_time - display_time);
				                                    });
				result[i] = *min;
			}
		}
	}
	return result;
}

std::shared_ptr<shard_accumulator::blit_handle> scenes::stream::accumulator_images::frame(uint64_t id) const
{
	auto & frame = latest_frames[id % latest_frames.size()];
	if (frame and frame->feedback.frame_index != id)
		return nullptr;
	return frame;
}

void scenes::stream::update_gui_position(xr::spaces controller, float predicted_display_period)
{
	std::optional<std::pair<glm::vec3, glm::quat>> aim = application::locate_controller(
	        application::space(controller),
	        application::space(xr::spaces::world),
	        predicted_display_time);

	if (not aim)
		return;

	auto [offset_position, offset_orientation] = input->offset[controller];

	auto world_controller_position = aim->first + glm::mat3_cast(aim->second * offset_orientation) * offset_position;
	auto world_controller_orientation = aim->second * offset_orientation;
	auto world_controller_direction = -glm::column(glm::mat3_cast(world_controller_orientation), 2);

	if (not recentering_context)
	{
		// First frame of recentering: get the GUI position relative to the controller

		// Compute the intersection of the ray with the GUI
		auto gui_controller_direction = glm::conjugate(world_gui_orientation) * world_controller_direction;
		auto gui_controller_position = glm::conjugate(world_gui_orientation) * (world_controller_position - world_gui_position);

		float lambda = -gui_controller_position.z / gui_controller_direction.z;
		auto gui_intersection = gui_controller_position + lambda * gui_controller_direction;

		auto viewport_size = imgui_ctx->layers()[0].size;
		if (std::isnan(lambda) or lambda < 0 or
		    std::abs(gui_intersection.x) > viewport_size.x / 2 or
		    std::abs(gui_intersection.y) > viewport_size.y / 2)
		{
			// Reset the relative GUI position if the ray does not intersect
			recentering_context.emplace(controller, glm::vec3{0, 0, -1}, glm::quat{1, 0, 0, 0});
		}
		else
		{
			glm::vec3 controller_gui_position = glm::conjugate(world_controller_orientation) * (world_gui_position - world_controller_position);
			glm::quat controller_gui_orientation = glm::conjugate(world_controller_orientation) * world_gui_orientation;

			recentering_context.emplace(controller, controller_gui_position, controller_gui_orientation);
		}
	}
	else
	{
		// Subsequent frames of recentering: keep the GUI locked to the controller
		auto & [_, controller_gui_position, controller_gui_orientation] = *recentering_context;

		if (auto gui_distance = application::read_action_float(controller == xr::spaces::aim_left ? gui_distance_left : gui_distance_right))
		{
			controller_gui_position.z *= std::pow(constants::stream::gui_max_layer_speed, gui_distance->second * predicted_display_period);
			controller_gui_position.z = -std::clamp<float>(-controller_gui_position.z, constants::stream::gui_min_layer_distance, constants::stream::gui_max_layer_distance);
		}

		world_gui_position = world_controller_position + world_controller_orientation * controller_gui_position;
		world_gui_orientation = world_controller_orientation * controller_gui_orientation;
	}
}

bool scenes::stream::is_interactable(stream_tab tab)
{
	switch (tab)
	{
		case stream_tab::stats:
		case stream_tab::settings:
		case stream_tab::foveation_settings:
		case stream_tab::applications:
		case stream_tab::application_launcher:
			return true;

		case stream_tab::hidden:
		case stream_tab::overlay_only:
		case stream_tab::compact:
			return false;
	}
	spdlog::warn("Invalid tab value {}", int(tab));
	return false;
}

bool scenes::stream::is_gui_interactable() const
{
	return is_interactable(gui_status);
}

void scenes::stream::reset_late_latch()
{
	late_latch = {};
	half_latch = {};
	compact_late_latch_sleep = 0;
}

uint32_t scenes::stream::sync_fps_divider()
{
	const uint32_t divider = std::max<uint32_t>(1, application::get_config().fps_divider);
	if (divider != active_fps_divider)
	{
		const bool was_divided = active_fps_divider > 1;
		const bool is_divided = divider > 1;
		active_fps_divider = divider;
		runtime_half_rate_streak = 0;
		last_runtime_throttled = false;
		reset_late_latch();
		if (is_divided and not was_divided)
			spdlog::info("Half-rate mode enabled (fps_divider={}): waiting for runtime pacing", divider);
		else if (not is_divided and was_divided)
			spdlog::info("Full-rate mode restored (fps_divider={}): re-enabling late_frame_selection and late_latch", divider);
		else
			spdlog::info("Divided framerate updated (fps_divider={})", divider);
	}
	return active_fps_divider;
}

void scenes::stream::before_wait_frame()
{
	// Late latch: the runtime measures the application frame time from the
	// return of xrWaitFrame, so sleeping after it makes the runtime predict
	// further ahead and the latency diverges. Sleep before calling it instead.
	//
	// At full rate the target display time is chosen on the vsync grid from the current time,
	// not from the previous predicted display time: when xrWaitFrame is called
	// too late for a vsync it returns the next one, and chasing that would keep
	// the application one period ahead at half the frame rate.
	const auto & traits = application::get_hmd_traits();
	late_latch.sleep_duration = 0;
	late_latch.target_display_time = 0;

	if (sync_fps_divider() > 1 and not half_latch.panel_period)
		return;

	const XrDuration period = display_time_period;
	// Wait for the work time window to be filled before trusting the p99
	if (traits.late_latch_safety_us == 0 or not last_should_render or state_ != state::streaming or
	    last_display_time == 0 or period == 0 or late_latch.work_count < late_latch.work_window / 4)
		return;

	const XrDuration budget = XrDuration(traits.late_latch_compositor_margin_us) * 1000 +
	                          XrDuration(late_latch.work_p99 * 1e9) +
	                          XrDuration(traits.late_latch_safety_us) * 1000;
	const XrTime now = instance.now();
	XrTime wake_up;
	if (half_latch.panel_period)
	{
		// A rejected slot can move the prediction a whole period ahead.
		// Give the runtime one unpaced wait to recover before sleeping again.
		if (late_latch.slot_rejected)
			return;
		const XrDuration lead = half_latch.minimum_lead(budget, late_latch.extra_safety);
		wake_up = half_latch.wake_up(last_display_time, now, lead);
		if (not wake_up)
			return;
		late_latch.target_display_time = last_display_time + 2 * half_latch.panel_period;
	}
	else
	{
		const XrDuration lead = budget + late_latch.extra_safety;
		const XrDuration phase = display_time_phase;
		// Earliest vsync that can be reached with the required lead.
		const XrTime target = ((now + lead - phase + period - 1) / period) * period + phase;
		late_latch.target_display_time = target;
		wake_up = target - lead;
	}
	if (wake_up > now)
	{
		late_latch.sleep_duration = wake_up - now;
		const timespec ts = instance.to_timespec(wake_up);
		while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR)
		{
		}
	}
}

void scenes::stream::late_latch_begin_frame(const XrFrameState & frame_state)
{
	if (sync_fps_divider() > 1 and not half_latch.panel_period)
		return;
	const XrDuration prediction = frame_state.predictedDisplayTime - instance.now();
	late_latch.window_prediction += prediction;
	if (half_latch.panel_period and not late_latch.target_display_time)
		half_latch.lead = prediction;
	const XrDuration period = half_latch.panel_period ? half_latch.panel_period : frame_state.predictedDisplayPeriod;
	late_latch.slot_rejected = late_latch.target_display_time and period and
	                           frame_state.predictedDisplayTime > late_latch.target_display_time + period / 2;
	late_latch.timing = true;
	late_latch.work_start = std::chrono::steady_clock::now();
	late_latch.submit_time.reset();
}

void scenes::stream::late_latch_end_frame(bool repeated_frame, bool skipped_frame)
{
	sync_fps_divider(); // draw_gui may have changed the divider
	if (not late_latch.timing)
		return;
	late_latch.timing = false;

	// Work time: CPU time from wake up to the xrEndFrame call, plus the GPU time
	// of the last frame. xrEndFrame itself is excluded: it blocks longer when
	// the frame is early, which would feed back into the wake up time.
	const auto submit = late_latch.submit_time.value_or(std::chrono::steady_clock::now());
	const float work = std::chrono::duration<float>(submit - late_latch.work_start).count() + timestamps.gpu_time;
	late_latch.work_times[late_latch.work_index] = work;
	late_latch.work_index = (late_latch.work_index + 1) % late_latch.work_window;
	late_latch.work_count = std::min(late_latch.work_count + 1, late_latch.work_window);

	// p99 of the window (the scheduling jitter makes the mean useless)
	std::array<float, late_latch_state::work_window> sorted;
	std::copy_n(late_latch.work_times.begin(), late_latch.work_count, sorted.begin());
	const size_t nth = late_latch.work_count * 99 / 100;
	std::nth_element(sorted.begin(), sorted.begin() + nth, sorted.begin() + late_latch.work_count);
	late_latch.work_p99 = sorted[nth];

	// Adaptive safety margin: fast increase when the runtime skips frames,
	// slow decrease after a calm period, evaluated once per window so that a
	// single burst of skips is not counted several times.
	++late_latch.frames_total;
	const bool half_rate = half_latch.panel_period > 0;
	const bool adapt = application::get_hmd_traits().late_latch_adaptive and
	                   (half_rate or late_latch.frames_total >= late_latch_state::warmup_frames);
	// Only a rejected slot (xrWaitFrame returned a later vsync than the one we
	// targeted) drives the safety margin: it is the precise signal that we called
	// it too late. Skipped display periods also happen for unrelated reasons
	// (system overlays, refresh rate changes) and are only reported.
	late_latch.window_rejected += late_latch.slot_rejected;
	// After an increase, give the runtime time to follow the new wake up time
	// before counting rejections again
	const bool settling = late_latch.settle_frames > 0;
	if (settling)
		--late_latch.settle_frames;
	const bool late = late_latch.slot_rejected and not settling;

	// Panic path: when most frames are late the runtime pipeline settles at half
	// the frame rate, so react within a few frames instead of a full window
	++late_latch.panic_frames;
	late_latch.panic_skips += late;
	// At half rate losing one slot costs two refreshes. Back off on the
	// first miss, including during warmup, and keep the settling interval.
	if (half_rate or late_latch.panic_frames >= late_latch_state::panic_window)
	{
		if (adapt and late_latch.panic_skips > late_latch_state::skip_ratio_panic * late_latch.panic_frames and late_latch.extra_safety < late_latch.extra_safety_cap)
		{
			late_latch.calm_windows = 0;
			late_latch.calm_windows_before_decrease = std::min(late_latch.calm_windows_before_decrease * 2, late_latch_state::calm_windows_max);
			late_latch.extra_safety = std::min(late_latch.extra_safety + late_latch_state::extra_safety_step_panic, late_latch.extra_safety_cap);
			late_latch.settle_frames = late_latch_state::settle_frames_after_increase;
			spdlog::info("late latch: {}/{} rejected frames, safety margin increased to {}us", late_latch.panic_skips, late_latch.panic_frames, late_latch.extra_safety / 1000);
		}
		late_latch.panic_frames = 0;
		late_latch.panic_skips = 0;
	}

	++late_latch.window_frames;
	late_latch.window_repeats += repeated_frame;
	late_latch.window_skips += skipped_frame;
	late_latch.window_late += late;
	late_latch.window_sleep += late_latch.sleep_duration;
	if (const auto & h = current_blit_handles[0]; h and h->feedback.blitted)
	{
		late_latch.window_latency += h->feedback.displayed - h->feedback.blitted;
		++late_latch.window_latency_count;
	}
	if (late_latch.window_frames >= late_latch_state::stats_window)
	{
		// Live cap for A/B tests: setprop debug.wivrn.late_latch_extra_safety_max <us>
		const XrDuration cap = std::min<XrDuration>(
		        XrDuration(env<uint32_t>("late_latch_extra_safety_max").value_or(late_latch_state::extra_safety_max / 1000)) * 1000,
		        late_latch_state::extra_safety_max);
		if (cap != late_latch.extra_safety_cap)
		{
			late_latch.extra_safety_cap = cap;
			spdlog::info("late latch: extra safety cap set to {}us", cap / 1000);
		}
		if (late_latch.extra_safety > cap)
			late_latch.extra_safety = cap;

		late_latch.repeat_ratio = float(late_latch.window_repeats) / late_latch.window_frames;
		late_latch.skip_ratio = float(late_latch.window_skips) / late_latch.window_frames;

		spdlog::info("late latch: sleep {:.2f}ms, work p99 {:.2f}ms, prediction {:.2f}ms, blitted->displayed {:.2f}ms, repeated {:.1f}%, skipped {:.1f}% (rejected {}), extra safety {}us",
		             late_latch.window_sleep * 1e-6 / late_latch.window_frames,
		             late_latch.work_p99 * 1e3,
		             late_latch.window_prediction * 1e-6 / late_latch.window_frames,
		             late_latch.window_latency_count ? late_latch.window_latency * 1e-6 / late_latch.window_latency_count : 0.,
		             100 * late_latch.repeat_ratio,
		             100 * late_latch.skip_ratio,
		             late_latch.window_rejected,
		             late_latch.extra_safety / 1000);
		late_latch.window_rejected = 0;
		late_latch.window_sleep = 0;
		late_latch.window_prediction = 0;
		late_latch.window_latency = 0;
		late_latch.window_latency_count = 0;

		const float late_ratio = float(late_latch.window_late) / late_latch.window_frames;
		if (not adapt)
		{
		}
		else if (late_ratio > late_latch_state::skip_ratio_high and late_latch.extra_safety < late_latch.extra_safety_cap)
		{
			late_latch.calm_windows = 0;
			late_latch.calm_windows_before_decrease = std::min(late_latch.calm_windows_before_decrease * 2, late_latch_state::calm_windows_max);
			late_latch.extra_safety = std::min(late_latch.extra_safety + late_latch_state::extra_safety_step_up, late_latch.extra_safety_cap);
			late_latch.settle_frames = late_latch_state::settle_frames_after_increase;
			spdlog::info("late latch: {:.1f}% rejected frames, safety margin increased to {}us", 100 * late_ratio, late_latch.extra_safety / 1000);
		}
		else if (half_rate ? late_latch.window_late == 0 : late_ratio < late_latch_state::skip_ratio_low)
		{
			if (late_latch.calm_windows < late_latch.calm_windows_before_decrease)
				++late_latch.calm_windows;
			else if (late_latch.extra_safety > 0)
			{
				late_latch.extra_safety = std::max<XrDuration>(late_latch.extra_safety - late_latch_state::extra_safety_step_down, 0);
				spdlog::info("late latch: safety margin decreased to {}us", late_latch.extra_safety / 1000);
			}
		}
		else
			late_latch.calm_windows = 0;

		late_latch.window_frames = 0;
		late_latch.window_repeats = 0;
		late_latch.window_skips = 0;
		late_latch.window_late = 0;
	}
}

void scenes::stream::render(const XrFrameState & frame_state)
{
	if (state_ == state::shutdown)
		application::pop_scene();

	display_time_phase = frame_state.predictedDisplayPeriod ? frame_state.predictedDisplayTime % frame_state.predictedDisplayPeriod : 0;
	display_time_period = frame_state.predictedDisplayPeriod;
	real_display_period = last_display_time ? frame_state.predictedDisplayTime - last_display_time : frame_state.predictedDisplayPeriod;
	last_display_time = frame_state.predictedDisplayTime;

	last_should_render = frame_state.shouldRender;

	std::shared_lock lock(decoder_mutex);
	if (not frame_state.shouldRender or decoders[0].empty() or decoders[1].empty() or state_ == state::shutdown)
	{
		runtime_half_rate_streak = 0;
		last_runtime_throttled = false;
		if (half_latch.panel_period)
			reset_late_latch();
		if (spacewarp)
			spacewarp->reset_history();
		if (flow_receiver)
			flow_receiver->reset();
		// TODO: stop/restart video stream
		session.begin_frame();
		session.end_frame(frame_state.predictedDisplayTime, {});
		return;
	}

	if (state_ == state::stalled)
	{
		network_session->send_control(from_headset::get_application_list{
		        .language = application::get_messages_info().language,
		        .country = application::get_messages_info().country,
		        .variant = application::get_messages_info().variant,
		});

		next_gui_status = stream_tab::hidden;
		application::pop_scene();
	}

	// The runtime skipped a display period since the last frame: we were too late
	const bool skipped_frame = half_latch.panel_period
	                                   ? half_latch.skipped(real_display_period)
	                                   : frame_state.predictedDisplayPeriod and real_display_period > frame_state.predictedDisplayPeriod * 3 / 2;

	// Work timer for late latch (the sleep itself happens in before_wait_frame)
	late_latch_begin_frame(frame_state);

	if (device.waitForFences(*fence, VK_TRUE, UINT64_MAX) == vk::Result::eTimeout)
		throw std::runtime_error("Vulkan fence timeout");

	// We don't need those after vkWaitForFences
	current_blit_handles.fill(nullptr);

	// The timestamps are only used for the stats panel: when nonblocking_gpu_query
	// is set, don't wait for them and keep the previous values if they are not ready
	if (query_pool_filled)
	{
		vk::QueryResultFlags flags = vk::QueryResultFlagBits::e64;
		if (not application::get_hmd_traits().nonblocking_gpu_query)
			flags |= vk::QueryResultFlagBits::eWait;
		auto [res, timestamps2] = query_pool.getResults<uint64_t>(
		        0,
		        size_gpu_timestamps,
		        size_gpu_timestamps * sizeof(uint64_t),
		        sizeof(uint64_t),
		        flags);

		if (res == vk::Result::eSuccess)
		{
			boost::pfr::for_each_field(timestamps, [n = 1, &timestamps2](float & t) mutable {
				t = (timestamps2[n++] - timestamps2[0]) * application::get_physical_device_properties().limits.timestampPeriod / 1e9;
			});
			if (spacewarp)
			{
				const float defov_ms = std::max(0.0f, timestamps.defoveate_time * 1000.0f);
				const float sw_ms = std::max(0.0f, (timestamps.gpu_time - timestamps.defoveate_time) * 1000.0f);
				spacewarp_depth_stats.defov_ms_sum += defov_ms;
				spacewarp_depth_stats.sw_ms_sum += sw_ms;
				++spacewarp_depth_stats.gpu_samples;
			}
		}
	}

	std::array<XrPosef, view_count> pose{};
	std::array<XrFovf, view_count> fov{};
	std::array<bool, view_count> valid_fov{};
	std::array<wivrn::to_headset::foveation_parameter, view_count> foveation;

	// Pick the cropped/full FOV mode and swapchain size from the current frames,
	// before begin_frame as it may recreate the swapchain. The frame actually
	// displayed is selected later, after the swapchain image is acquired with
	// late frame selection.
	int32_t pre_max_width = 0;
	int32_t pre_max_height = 0;
	{
		auto blit_handles = common_frame(frame_state.predictedDisplayTime);
		for (size_t i = 0; i < view_count; ++i)
		{
			const auto & blit_handle = blit_handles[i];
			if (!blit_handle)
				continue;

			fov[i] = blit_handle->view_info.fov[i];
			valid_fov[i] = true;
			auto extent = stream_defoveator::defoveated_size(blit_handle->view_info.foveation[i]);
			pre_max_width = std::max(pre_max_width, extent.width);
			pre_max_height = std::max(pre_max_height, extent.height);
		}

		if (pre_max_width > 0 and pre_max_height > 0)
			ensure_swapchain(foveation_center.is_cropped(fov, valid_fov), pre_max_width, pre_max_height);
	}

	const uint32_t fps_div = sync_fps_divider();
	const float panel_hz = panel_refresh_rate > 1.f ? panel_refresh_rate : (video_stream_description ? video_stream_description->refresh_rate : 0.f);
	const XrDuration panel_period = panel_hz > 1.f ? static_cast<XrDuration>(1'000'000'000.0 / panel_hz) : frame_state.predictedDisplayPeriod;
	const XrDuration effective_step = std::max<XrDuration>(real_display_period.load(), frame_state.predictedDisplayPeriod);
	if (fps_div > 1 and panel_period > 0 and effective_step >= panel_period * 3 / 2)
		runtime_half_rate_streak = std::min(runtime_half_rate_streak + 1u, 4u);
	else
		runtime_half_rate_streak = 0;

	const bool runtime_throttled = (fps_div > 1) and (runtime_half_rate_streak >= 2u);
	if (runtime_throttled != last_runtime_throttled)
	{
		last_runtime_throttled = runtime_throttled;
		spdlog::info("Half-rate pacing: runtime_throttled={} (step={}us, panel_period={}us)",
		             runtime_throttled,
		             effective_step / 1000,
		             panel_period / 1000);
	}
	ensure_spacewarp(
	        fps_div > 1 and
	        system.space_warp_supported() and
	        application::get_hmd_traits().spacewarp_enabled);

	session.begin_frame();

#if WIVRN_FEATURE_RENDERDOC
	renderdoc_begin(*vk_instance);
#endif
	command_buffer.reset();
	command_buffer.begin(vk::CommandBufferBeginInfo{
	        .flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit,
	});

	// Keep a reference to the resources needed to blit the images until vkWaitForFences

	command_buffer.resetQueryPool(*query_pool, 0, size_gpu_timestamps);
	command_buffer.writeTimestamp(vk::PipelineStageFlagBits::eTopOfPipe, *query_pool, 0);

	bool use_alpha = false;
	XrTime now = 0;

	std::array<stream_defoveator::input, view_count> images;

	// Search for frame with desired display time on all decoders
	// If no such frame exists, use the latest frame for each decoder
	auto select_frames = [&]() {
		current_blit_handles = common_frame(frame_state.predictedDisplayTime);
		if (current_blit_handles[0] and current_blit_handles[1] and
		    current_blit_handles[0]->feedback.frame_index == current_blit_handles[1]->feedback.frame_index)
		{
			std::unique_lock lock(frames_mutex);
			last_displayed_frame_index = current_blit_handles[0]->feedback.frame_index;
		}
		// Sample after common_frame (and after swapchain.wait() in the late
		// selection path) so feedback.blitted reflects the actual selection time
		// and is never earlier than received_from_decoder.
		now = instance.now();
		valid_fov.fill(false);
		for (size_t i = 0; i < view_count + use_alpha; ++i)
		{
			auto & blit_handle = current_blit_handles[i];
			if (not blit_handle)
			{
				if (i == view_count)
					use_alpha = false;
				continue;
			}

			blit_handle->feedback.blitted = now;
			if (blit_handle->feedback.blitted - blit_handle->feedback.received_from_decoder > 1'000'000'000)
				set_state(state::stalled);
			++blit_handle->feedback.times_displayed;
			blit_handle->feedback.displayed = frame_state.predictedDisplayTime;

			use_alpha = blit_handle->view_info.alpha;

#if WIVRN_USE_V4L2
			if (blit_handle->foreign_queue_family != vk::QueueFamilyIgnored)
			{
				// decoder completed its write before handing us this image
				// acquire ownership from the external media engine before sampling it
				vk::ImageMemoryBarrier barrier{
				        .srcAccessMask = vk::AccessFlagBits::eNone,
				        .dstAccessMask = vk::AccessFlagBits::eShaderRead,
				        .oldLayout = blit_handle->current_layout,
				        .newLayout = vk::ImageLayout::eGeneral,
				        .srcQueueFamilyIndex = blit_handle->foreign_queue_family,
				        .dstQueueFamilyIndex = queue_family_index,
				        .image = blit_handle->image,
				        .subresourceRange = {
				                .aspectMask = vk::ImageAspectFlagBits::eColor,
				                .levelCount = 1,
				                .layerCount = 1,
				        },
				};

				command_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eTopOfPipe,
				                               vk::PipelineStageFlagBits::eFragmentShader,
				                               {},
				                               {},
				                               {},
				                               barrier);
				blit_handle->current_layout = vk::ImageLayout::eGeneral;
			}
			else
#endif
			        if (blit_handle->current_layout == vk::ImageLayout::eUndefined)
			{
				vk::ImageMemoryBarrier barrier{
				        .srcAccessMask = vk::AccessFlagBits::eNone,
				        .dstAccessMask = vk::AccessFlagBits::eMemoryRead,
				        .oldLayout = vk::ImageLayout::eUndefined,
				        .newLayout = vk::ImageLayout::eGeneral,
				        .image = blit_handle->image,
				        .subresourceRange = {
				                .aspectMask = vk::ImageAspectFlagBits::eColor,
				                .levelCount = 1,
				                .layerCount = 1,
				        },
				};

				command_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eAllCommands, {}, {}, {}, barrier);
				blit_handle->current_layout = vk::ImageLayout::eGeneral;
			}

			if (i < view_count)
			{
				foveation[i] = blit_handle->view_info.foveation[i];
				pose[i] = blit_handle->view_info.pose[i];
				fov[i] = blit_handle->view_info.fov[i];
				valid_fov[i] = true;
				// colour image
				images[i] = {
				        .rgb = blit_handle->image_view,
				        .sampler_rgb = decoders[i].decoder->sampler(),
				        .rect_rgb = {
				                .extent = blit_handle->extent,
				        },
				        .layout_rgb = blit_handle->current_layout,
				};
			}
			else
			{
				// alpha image, must set for each view
				for (int j = 0; j < view_count; ++j)
				{
					images[j].a = blit_handle->image_view;
					images[j].sampler_a = decoders[i].decoder->sampler();
					images[j].rect_a = vk::Rect2D{
					        // in full size pixels
					        .offset = {
					                .x = j * video_stream_description->width,
					        },
					        .extent = {
					                .width = blit_handle->extent.width * 2,
					                .height = blit_handle->extent.height * 2,
					        },
					};
					images[j].layout_a = blit_handle->current_layout;
				}
			}
		}
	};

	// Allow the headset to time warp if we are redisplaying a frame.
	// When the OpenXR runtime itself throttles xrWaitFrame to half rate (VSnc=2),
	// discarding a frame drops output to quarter rate, so keep submitting every wait slot.
	auto should_render = [&]() {
		return (not application::get_hmd_traits().discard_frame) or
		       runtime_throttled or
		       std::ranges::any_of(current_blit_handles, [](const auto & h) { return h and h->feedback.times_displayed < 2; }) or
		       is_gui_interactable();
	};

	auto compute_extents = [](const std::array<wivrn::to_headset::foveation_parameter, view_count> & foveation, XrExtent2Di extents[view_count]) {
		XrExtent2Di max{};
		for (size_t i = 0; i < view_count; ++i)
		{
			extents[i] = stream_defoveator::defoveated_size(foveation[i]);
			max.width = std::max(max.width, extents[i].width);
			max.height = std::max(max.height, extents[i].height);
		}
		return max;
	};

	// Late frame selection: acquire the swapchain image first (already sized
	// before begin_frame), and only then pick the decoded frame so that the
	// newest possible one is displayed.
	// Disabled when fps_divider > 1 unless the runtime already throttles xrWaitFrame
	// (VSnc=2), so unthrottled half-rate mode uses should_render() + discard_frame.
	const bool late_selection = application::get_hmd_traits().late_frame_selection and swapchain and (fps_div == 1 or runtime_throttled);

	if (not late_selection)
		select_frames();

	bool render_frame = late_selection or should_render();
	bool submitted_spacewarp = false;
	XrExtent2Di extents[view_count];
	int image_index = -1;

	if (render_frame)
	{
		if (late_selection)
		{
			assert(swapchain);
			foveation_center.update(fov, valid_fov, swapchain, frame_state.predictedDisplayTime);
			image_index = swapchain.acquire();
			swapchain.wait();

			select_frames();

			// The image is already acquired: a repeated frame is rendered again
			// instead of taking the discard_frame path. Releasing the image
			// without rendering to it makes the compositor show it anyway and
			// causes a visible glitch on every repeated frame.
			XrExtent2Di max = compute_extents(foveation, extents);
			const bool new_cropped = foveation_center.is_cropped(fov, valid_fov);
			// Only attempt to grow if the newly selected frame actually requires a
			// larger swapchain than what was already tried before begin_frame.
			const bool need_grow = (max.width > pre_max_width or max.height > pre_max_height) and
			                       (swapchain.width() < max.width or swapchain.height() < max.height);
			if (max.width > 0 and max.height > 0 and
			    (need_grow or foveation_center.needs_swapchain_recreation(new_cropped)))
			{
				// Resolution or FOV crop mode changed between begin_frame and frame selection, rare
				swapchain.release();
				ensure_swapchain(new_cropped, max.width, max.height);
				foveation_center.update(fov, valid_fov, swapchain, frame_state.predictedDisplayTime);
				image_index = swapchain.acquire();
				swapchain.wait();
			}
		}
		else
		{
			XrExtent2Di max = compute_extents(foveation, extents);
			const bool new_cropped = foveation_center.is_cropped(fov, valid_fov);
			const bool need_grow = (max.width > pre_max_width or max.height > pre_max_height) and
			                       (not swapchain or swapchain.width() < max.width or swapchain.height() < max.height);
			if (max.width > 0 and max.height > 0 and
			    (need_grow or foveation_center.needs_swapchain_recreation(new_cropped)))
			{
				ensure_swapchain(new_cropped, max.width, max.height);
			}
			assert(swapchain);
			foveation_center.update(fov, valid_fov, swapchain, frame_state.predictedDisplayTime);
			image_index = swapchain.acquire();
			swapchain.wait();
		}

		assert(swapchain);
		assert(image_index >= 0);

		for (size_t i = 0; i < view_count; ++i)
		{
			extents[i].width = std::min(extents[i].width, swapchain.width());
			extents[i].height = std::min(extents[i].height, swapchain.height());
		}

		// defoveate the image, apply scale/bias
		switch (gui_status)
		{
			case stream_tab::hidden:
			case stream_tab::foveation_settings:
			case stream_tab::compact:
			case stream_tab::overlay_only:
				dimming = dimming - frame_state.predictedDisplayPeriod / (1e9 * constants::stream::fade_duration);
				break;
			case stream_tab::stats:
			case stream_tab::settings:
			case stream_tab::applications:
			case stream_tab::application_launcher:
				dimming = dimming + frame_state.predictedDisplayPeriod / (1e9 * constants::stream::fade_duration);
				break;
		}

		dimming = std::clamp<float>(dimming, 0, 1);
		float x = dimming * dimming * (3 - 2 * dimming); // Easing function

		const float scale = std::lerp(1, constants::stream::dimming_scale, x);
		const float bias = std::lerp(0, constants::stream::dimming_bias, x);

		defoveator->defoveate(command_buffer,
		                      foveation,
		                      images,
		                      {scale, scale, scale, 1.},
		                      {bias, bias, bias, 0.},
		                      image_index);
		command_buffer.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *query_pool, 1);

		std::optional<stream_spacewarp::acquired_frame> sw_frame;
		std::optional<std::array<XrCompositionLayerSpaceWarpInfoFB, view_count>> space_warp_info;
		if (spacewarp)
			spacewarp->poll_live_properties();
		const bool frame_cropped = foveation_center.is_cropped(fov, valid_fov);
		const bool submit_spacewarp =
		        spacewarp.has_value() and
		        spacewarp->live_enabled() and
		        not is_gui_interactable() and
		        (not frame_cropped or application::get_hmd_traits().spacewarp_allow_cropped_fov);
		update_spacewarp_gpu_boost(submit_spacewarp and spacewarp->gpu_boost_enabled());
		if (submit_spacewarp)
		{
			try
			{
				const bool have_both_eyes = current_blit_handles[0] and current_blit_handles[1];
				const uint64_t frame_idx = have_both_eyes ? current_blit_handles[0]->feedback.frame_index : 0;
				const bool eye_frames_match =
				        have_both_eyes and
				        current_blit_handles[0]->feedback.frame_index == current_blit_handles[1]->feedback.frame_index;
				const bool repeated =
				        std::ranges::any_of(current_blit_handles, [](const auto & h) { return h and h->feedback.times_displayed >= 2; });

				// Stage 2: non-blocking lookup of the depth map matching the displayed video frame
				std::shared_ptr<const wivrn::decoded_depth_frame> depth_frame;
				bool depth_stream_active = false;
				if (depth_receiver)
				{
					if (eye_frames_match)
						depth_frame = depth_receiver->lookup(frame_idx);
					depth_stream_active = depth_receiver->active(std::chrono::milliseconds(500));
				}
				auto sw_depth = spacewarp->select_depth(depth_frame.get(), depth_stream_active);
				// Stage 2B receive-only snapshot at the exact SpaceWarp query deadline (no fusion).
				const auto flow_query_time = std::chrono::steady_clock::now();
				const auto flow_prev_hist = spacewarp->history_frame_index();
				std::shared_ptr<const wivrn::decoded_flow_frame> flow_frame;
				if (flow_receiver and eye_frames_match and sw_depth.frame)
					flow_frame = flow_receiver->lookup(frame_idx);
				// Opt-in per-frame diagnostics. Keep both timestamps on the headset's steady clock.
				static const bool log_mv_timing = env<bool>("spacewarp_mv_timing").value_or(false);
				if (log_mv_timing)
				{
					const auto * f = sw_depth.frame;
					const auto lead_us = f ? std::chrono::duration_cast<std::chrono::microseconds>(
					                                 std::chrono::steady_clock::now() - f->ready_at).count()
					                       : -1;
					const char * mode = !f || !f->has_residual_mv ? "none" :
					                    (f->flags & spacewarp_flag_mv_absolute) ? "absolute" : "residual";
					spdlog::info("SpaceWarp lookup frame={} eyes_match={} repeated={} depth_lead_us={} avatar={}",
					             frame_idx, eye_frames_match, repeated, lead_us, mode);
				}

				if (spacewarp->force_const_depth())
					++spacewarp_depth_stats.forced;
				else if (sw_depth.frame)
					++spacewarp_depth_stats.real;
				else if (depth_frame)
					++spacewarp_depth_stats.marker;
				else if (depth_stream_active)
					++spacewarp_depth_stats.missing;
				else
					++spacewarp_depth_stats.idle;
				if (frame_state.predictedDisplayTime - spacewarp_depth_stats.last_log > 10'000'000'000)
				{
					if (spacewarp_depth_stats.last_log and depth_receiver)
					{
						const auto rx = depth_receiver->get_stats();
						const uint64_t avg_decode_us = rx.frames_decoded ? (rx.decode_time_ns / rx.frames_decoded) / 1000 : 0;
						const float avg_defov_ms = spacewarp_depth_stats.gpu_samples ? (spacewarp_depth_stats.defov_ms_sum / spacewarp_depth_stats.gpu_samples) : 0.0f;
						const float avg_sw_ms = spacewarp_depth_stats.gpu_samples ? (spacewarp_depth_stats.sw_ms_sum / spacewarp_depth_stats.gpu_samples) : 0.0f;
						spdlog::info("SpaceWarp depth: real={} marker={} missing={} idle={} forced={} delta(used/none/mis/rej/off)={}/{}/{}/{}/{} skip(rep/gap/dt/pose/disc/oth)={}/{}/{}/{}/{}/{} ov={} hands={} gpu(defov/sw)={:.2f}/{:.2f}ms | rx shards={} dup={} invalid={} stale={} decoded={} failed={} evicted={} queue_drop={} avg_decode_us={}",
						             spacewarp_depth_stats.real,
						             spacewarp_depth_stats.marker,
						             spacewarp_depth_stats.missing,
						             spacewarp_depth_stats.idle,
						             spacewarp_depth_stats.forced,
						             spacewarp_depth_stats.delta_used,
						             spacewarp_depth_stats.delta_none,
						             spacewarp_depth_stats.delta_mismatch,
						             spacewarp_depth_stats.delta_rejected,
						             spacewarp_depth_stats.delta_off,
						             spacewarp_depth_stats.skip_repeated,
						             spacewarp_depth_stats.skip_idx_gap,
						             spacewarp_depth_stats.skip_dt_jump,
						             spacewarp_depth_stats.skip_pose_jump,
						             spacewarp_depth_stats.skip_disc,
						             spacewarp_depth_stats.skip_other,
						             spacewarp_depth_stats.overlay_frames,
						             spacewarp_depth_stats.hand_frames,
						             avg_defov_ms,
						             avg_sw_ms,
						             rx.shards_received,
						             rx.shards_duplicate,
						             rx.shards_invalid,
						             rx.shards_stale,
						             rx.frames_decoded,
						             rx.frames_decode_failed,
						             rx.frames_evicted_incomplete,
						             rx.frames_dropped_queue,
						             avg_decode_us);
						if (flow_receiver)
						{
							const auto frx = flow_receiver->get_stats();
							if (frx.shards_received > 0)
							{
								const double win_s = std::max(1e-3, double(frame_state.predictedDisplayTime - spacewarp_depth_stats.last_log) / 1e9);
								const uint64_t d_bytes = frx.compressed_bytes >= spacewarp_flow_stats.prev_rx_bytes ? frx.compressed_bytes - spacewarp_flow_stats.prev_rx_bytes : 0;
								const uint64_t d_dec = frx.frames_decoded >= spacewarp_flow_stats.prev_rx_decoded ? frx.frames_decoded - spacewarp_flow_stats.prev_rx_decoded : 0;
								const uint64_t d_ns = frx.decode_time_ns >= spacewarp_flow_stats.prev_rx_decode_ns ? frx.decode_time_ns - spacewarp_flow_stats.prev_rx_decode_ns : 0;
								const uint64_t d_late_match = frx.frames_late_match >= spacewarp_flow_stats.prev_rx_late_match ? frx.frames_late_match - spacewarp_flow_stats.prev_rx_late_match : 0;
								const uint64_t d_late_mis = frx.frames_late_mismatch >= spacewarp_flow_stats.prev_rx_late_mismatch ? frx.frames_late_mismatch - spacewarp_flow_stats.prev_rx_late_mismatch : 0;
								const double rx_mbps = double(d_bytes) * 8.0 / win_s / 1e6;
								const uint64_t flow_avg_dec_us = d_dec ? (d_ns / d_dec) / 1000 : 0;
								auto pct_ms = [](std::vector<uint32_t> & v, size_t p) -> double {
									if (v.empty())
										return 0.0;
									std::ranges::sort(v);
									const size_t idx = std::min(v.size() - 1, ((v.size() * p + 99) / 100) - 1);
									return double(v[idx]) / 1000.0;
								};
								auto late_us = flow_receiver->take_late_samples();
								const double lead_p50 = pct_ms(spacewarp_flow_stats.lead_us, 50);
								const double lead_p95 = pct_ms(spacewarp_flow_stats.lead_us, 95);
								const double late_p50 = pct_ms(late_us, 50);
								const double late_p95 = pct_ms(late_us, 95);
								const double late_p99 = pct_ms(late_us, 99);
								const double on_time_pct = spacewarp_flow_stats.eligible ? 100.0 * spacewarp_flow_stats.ready_match / spacewarp_flow_stats.eligible : 0.0;
								const double fused_pct = spacewarp_flow_stats.eligible ? 100.0 * spacewarp_flow_stats.fused / spacewarp_flow_stats.eligible : 0.0;
								spdlog::info("SpaceWarp flow: eligible={} fused={}({:.1f}%) ready={}/{}({:.1f}%) off={} inv_f={} not_ready={} lead(p50/p95)={:.2f}/{:.2f}ms late={}/{}({:.2f}/{:.2f}/{:.2f}ms) | rx mbps={:.2f} shards={} dup={} inv={} stale={} dec={} fail={} evict={} qdrop={} avg_dec_us={}",
								             spacewarp_flow_stats.eligible,
								             spacewarp_flow_stats.fused,
								             fused_pct,
								             spacewarp_flow_stats.ready_match,
								             spacewarp_flow_stats.ready_mismatch,
								             on_time_pct,
								             spacewarp_flow_stats.off,
								             spacewarp_flow_stats.invalid,
								             spacewarp_flow_stats.not_ready,
								             lead_p50,
								             lead_p95,
								             d_late_match,
								             d_late_mis,
								             late_p50,
								             late_p95,
								             late_p99,
								             rx_mbps,
								             frx.shards_received,
								             frx.shards_duplicate,
								             frx.shards_invalid,
								             frx.shards_stale,
								             frx.frames_decoded,
								             frx.frames_failed,
								             frx.frames_evicted,
								             frx.frames_dropped,
								             flow_avg_dec_us);
								spacewarp_flow_stats.prev_rx_bytes = frx.compressed_bytes;
								spacewarp_flow_stats.prev_rx_decoded = frx.frames_decoded;
								spacewarp_flow_stats.prev_rx_decode_ns = frx.decode_time_ns;
								spacewarp_flow_stats.prev_rx_late_match = frx.frames_late_match;
								spacewarp_flow_stats.prev_rx_late_mismatch = frx.frames_late_mismatch;
							}
							spacewarp_flow_stats.eligible = 0;
							spacewarp_flow_stats.fused = 0;
							spacewarp_flow_stats.off = 0;
							spacewarp_flow_stats.invalid = 0;
							spacewarp_flow_stats.ready_match = 0;
							spacewarp_flow_stats.ready_mismatch = 0;
							spacewarp_flow_stats.not_ready = 0;
							spacewarp_flow_stats.lead_us.clear();
						}
					}
					const XrTime last_log = frame_state.predictedDisplayTime;
					spacewarp_depth_stats = {};
					spacewarp_depth_stats.last_log = last_log;
				}

				sw_frame.emplace(spacewarp->acquire());
				stream_spacewarp::frame_input sw_input{
				        .frame_index = frame_idx,
				        .eye_frames_match = eye_frames_match,
				        .repeated_frame = repeated,
				        .predicted_display_time = frame_state.predictedDisplayTime,
				        .predicted_display_period = frame_state.predictedDisplayPeriod,
				        .fps_divider = active_fps_divider,
				        .height_offset = application::get_config().get_height_offset(),
				        .cropped = frame_cropped,
				        .use_alpha = use_alpha,
				        .external_discontinuity = spacewarp_discontinuity.exchange(false),
				        .pose = pose,
				        .fov = fov,
				        .app_delta = sw_depth.frame ? sw_depth.frame->app_delta : std::nullopt,
				        .hands = depth_frame ? depth_frame->hands : std::array<std::optional<XrPosef>, 2>{},
				        .overlays = depth_frame ? std::span<const wivrn::to_headset::spacewarp_data_shard::overlay_t>(depth_frame->overlays)
				                                : std::span<const wivrn::to_headset::spacewarp_data_shard::overlay_t>{},
				        .depth = sw_depth,
				        .flow_frame = flow_frame.get(),
				};
				space_warp_info = spacewarp->record(command_buffer, *sw_frame, sw_input);
				if (flow_receiver and sw_depth.frame and flow_prev_hist and
				    spacewarp->last_skip_reason() == stream_spacewarp::skip_reason::none)
				{
					++spacewarp_flow_stats.eligible;
					switch (spacewarp->last_flow_status())
					{
						case stream_spacewarp::flow_status::used:
							++spacewarp_flow_stats.fused;
							break;
						case stream_spacewarp::flow_status::off:
							++spacewarp_flow_stats.off;
							break;
						case stream_spacewarp::flow_status::invalid:
							++spacewarp_flow_stats.invalid;
							break;
						default:
							break;
					}
					if (flow_frame)
					{
						if (flow_frame->prev_frame_idx == *flow_prev_hist)
						{
							++spacewarp_flow_stats.ready_match;
							const int64_t lead_us = std::max<int64_t>(
							        0,
							        std::chrono::duration_cast<std::chrono::microseconds>(flow_query_time - flow_frame->ready_at).count());
							if (spacewarp_flow_stats.lead_us.size() < 4096)
								spacewarp_flow_stats.lead_us.push_back(static_cast<uint32_t>(std::min<int64_t>(lead_us, std::numeric_limits<uint32_t>::max())));
						}
						else
						{
							++spacewarp_flow_stats.ready_mismatch;
						}
					}
					else
					{
						++spacewarp_flow_stats.not_ready;
						flow_receiver->record_missed_query(frame_idx, *flow_prev_hist, flow_query_time);
					}
				}
				if (spacewarp->last_overlay_count() > 0)
					++spacewarp_depth_stats.overlay_frames;
				if (spacewarp->last_active_hands() > 0)
					++spacewarp_depth_stats.hand_frames;
				switch (spacewarp->last_skip_reason())
				{
					case stream_spacewarp::skip_reason::none:
						break;
					case stream_spacewarp::skip_reason::repeated:
						++spacewarp_depth_stats.skip_repeated;
						break;
					case stream_spacewarp::skip_reason::idx_gap:
						++spacewarp_depth_stats.skip_idx_gap;
						break;
					case stream_spacewarp::skip_reason::dt_jump:
						++spacewarp_depth_stats.skip_dt_jump;
						break;
					case stream_spacewarp::skip_reason::pose_jump:
						++spacewarp_depth_stats.skip_pose_jump;
						break;
					case stream_spacewarp::skip_reason::ext_disc:
					case stream_spacewarp::skip_reason::depth_disc:
						++spacewarp_depth_stats.skip_disc;
						break;
					default:
						++spacewarp_depth_stats.skip_other;
						break;
				}
				switch (spacewarp->last_app_delta_status())
				{
					case stream_spacewarp::app_delta_status::used:
						++spacewarp_depth_stats.delta_used;
						break;
					case stream_spacewarp::app_delta_status::none:
						++spacewarp_depth_stats.delta_none;
						break;
					case stream_spacewarp::app_delta_status::mismatch:
						++spacewarp_depth_stats.delta_mismatch;
						break;
					case stream_spacewarp::app_delta_status::rejected:
						++spacewarp_depth_stats.delta_rejected;
						break;
					case stream_spacewarp::app_delta_status::off:
						++spacewarp_depth_stats.delta_off;
						break;
					case stream_spacewarp::app_delta_status::not_applicable:
						break;
				}
			}
			catch (std::exception & e)
			{
				spdlog::error("XR_FB_space_warp frame render failed: {}", e.what());
				sw_frame.reset();
				space_warp_info.reset();
				spacewarp->reset_history();
				if (flow_receiver)
					flow_receiver->reset();
				spacewarp_discontinuity = true;
			}
		}
		else if (spacewarp)
		{
			spacewarp->reset_history();
			if (flow_receiver)
				flow_receiver->reset();
			spacewarp_discontinuity = false;
		}

#if WIVRN_USE_V4L2
		// the blit handles keep CAPTURE buffers alive until this cmd buffer's fence has completed
		inplace_vector<vk::ImageMemoryBarrier, decoder_count> foreign_release_barriers;
		for (const auto & handle: current_blit_handles)
		{
			if (handle && handle->foreign_queue_family != vk::QueueFamilyIgnored)
			{
				foreign_release_barriers.push_back({
				        .srcAccessMask = vk::AccessFlagBits::eShaderRead,
				        .dstAccessMask = vk::AccessFlagBits::eNone,
				        .oldLayout = handle->current_layout,
				        .newLayout = vk::ImageLayout::eGeneral,
				        .srcQueueFamilyIndex = queue_family_index,
				        .dstQueueFamilyIndex = handle->foreign_queue_family,
				        .image = handle->image,
				        .subresourceRange = {
				                .aspectMask = vk::ImageAspectFlagBits::eColor,
				                .levelCount = 1,
				                .layerCount = 1,
				        },
				});
				handle->current_layout = vk::ImageLayout::eGeneral;
			}
		}
		if (!foreign_release_barriers.empty())
		{
			command_buffer.pipelineBarrier(vk::PipelineStageFlagBits::eFragmentShader,
			                               vk::PipelineStageFlagBits::eBottomOfPipe,
			                               {},
			                               {},
			                               {},
			                               foreign_release_barriers);
		}
#endif

		command_buffer.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *query_pool, 2);

		command_buffer.end();
		vk::SubmitInfo submit_info;
		submit_info.setCommandBuffers(*command_buffer);

		inplace_vector<vk::Semaphore, decoder_count> semaphores;
		inplace_vector<uint64_t, decoder_count> semaphore_vals;
		inplace_vector<vk::PipelineStageFlags, decoder_count> wait_stages;
		for (auto b: current_blit_handles)
		{
			if (b and b->semaphore)
			{
				assert(b->semaphore_val);
				semaphores.push_back(b->semaphore);
				semaphore_vals.push_back(*b->semaphore_val);
				wait_stages.push_back(vk::PipelineStageFlagBits::eFragmentShader);
			}
		}
		submit_info.setWaitDstStageMask(wait_stages);
		submit_info.setWaitSemaphores(semaphores);
		vk::TimelineSemaphoreSubmitInfo sem_info{
		        .waitSemaphoreValueCount = uint32_t(semaphore_vals.size()),
		        .pWaitSemaphoreValues = semaphore_vals.data(),
		};
		submit_info.pNext = &sem_info;

		device.resetFences(*fence);
		queue.lock()->submit(submit_info, *fence);
		query_pool_filled = true;
#if WIVRN_FEATURE_RENDERDOC
		renderdoc_end(*vk_instance);
#endif
		swapchain.release();
		if (sw_frame)
			sw_frame->release();

		if (use_alpha)
			session.enable_passthrough(system);
		else
			session.disable_passthrough();

		if (application::get_config().keyboard_passthrough_enabled)
		{
			// this is a young feature exercising several brand new OpenXR
			// extensions: never let a failure here (e.g. a rejected XR call)
			// take down the render thread via an uncaught exception
			try
			{
				session.get_keyboard_passthrough().enable();
				session.get_keyboard_passthrough().update(instance, session, application::space(xr::spaces::world), frame_state.predictedDisplayTime);
			}
			catch (std::exception & e)
			{
				spdlog::error("keyboard_passthrough: disabling after an error: \"{}\"", e.what());
				auto & config = application::get_config();
				config.keyboard_passthrough_enabled = false;
				config.save();
				session.get_keyboard_passthrough().disable();
			}
		}
		else
		{
			session.get_keyboard_passthrough().disable();
		}

		render_start(use_alpha, frame_state.predictedDisplayTime);

		// full-FOV dummy layer for Meta foveation, used when cropping FOV
		if (auto layer = foveation_center.get_layer())
			add_projection_layer(layer->flags, layer->space, layer->views);

		// Add the layer with the streamed content
		std::array<XrCompositionLayerProjectionView, view_count> layer_view;
		for (uint32_t view = 0; view < view_count; view++)
		{
			layer_view[view] =
			        {
			                .type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW,
			                .pose = pose[view],
			                .fov = fov[view],

			                .subImage = {
			                        .swapchain = swapchain,
			                        .imageRect = {
			                                .offset = {0, 0},
			                                .extent = extents[view],
			                        },
			                        .imageArrayIndex = view,
			                },
			        };
		}
		add_projection_layer(
		        use_alpha ? XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT : 0,
		        application::space(xr::spaces::world),
		        layer_view);

		if (space_warp_info)
			set_space_warp(*space_warp_info);

		if (const configuration::openxr_post_processing_settings openxr_post_processing = application::get_config().openxr_post_processing;
		    (openxr_post_processing.sharpening | openxr_post_processing.super_sampling) > 0)
			set_layer_settings(openxr_post_processing.sharpening | openxr_post_processing.super_sampling);

		accumulate_metrics(frame_state.predictedDisplayTime, current_blit_handles, timestamps);

		draw_gui(frame_state.predictedDisplayTime, frame_state.predictedDisplayPeriod);

		try
		{
			if (late_latch.timing)
				late_latch.submit_time = std::chrono::steady_clock::now();
			render_end();
			submitted_spacewarp = space_warp_info.has_value();
		}
		catch (std::system_error & e)
		{
			if (e.code().category() == xr::error_category() and e.code().value() == XR_ERROR_POSE_INVALID)
				spdlog::info("Invalid pose submitted");
			else
				throw;
		}
	}

	// Network operations may be blocking, do them once everything was submitted
	{
		// Keep a copy of the feedback packets as they can be modified if they're encrypted
		inplace_vector<from_headset::feedback, decoder_count> feedbacks;
		// +1 for optional foveation packet
		inplace_vector<serialization_packet, decoder_count + 1> packets;

		feedbacks.reserve(current_blit_handles.size());
		packets.reserve(current_blit_handles.size());

		for (const auto & handle: current_blit_handles)
		{
			if (handle)
			{
				auto & packet = packets.emplace_back();
				wivrn_session::control_socket_t::serialize(packet, feedbacks.emplace_back(handle->feedback));
			}
		}
		if (auto foveation_packet = foveation_center.take_packet())
		{
			auto & packet = packets.emplace_back();
			wivrn_session::control_socket_t::serialize(packet, *foveation_packet);
		}
		if (not packets.empty())
		{
			try
			{
				network_session->send_control(std::span(packets));
			}
			catch (std::exception & e)
			{
				spdlog::warn("Exception while sending feedback packet: {}", e.what());
			}
		}
	}

	auto show_gamepad_toast = [this, now](bool enabled) {
		{
			auto toast = gui_toast.lock();
			toast->emplace(enabled
			                       ? _("Now emulating a gamepad. Double-click both grips to go back to using VR controllers.")
			                       : _("No longer emulating a gamepad."),
			               false);
		}
		gui_status_last_change = now;
	};

	if (not application::get_config().emulated_gamepad)
	{
		if (gamepad_mode.exchange(false))
		{
			scheduled_derived_pose = now;
			show_gamepad_toast(false);
			spdlog::info("Controller gamepad emulation disabled due to setting change");
		}
		gamepad_chord.reset();
	}
	else if (gamepad_chord.check(now))
	{
		const bool enabled = not gamepad_mode.load();
		gamepad_mode = enabled;
		if (not enabled)
			scheduled_derived_pose = now;
		show_gamepad_toast(enabled);
		spdlog::info("Controller gamepad mode {}", enabled ? "enabled" : "disabled");
	}

	read_actions();

	if (application::get_config().enable_stream_gui)
	{
		XrActionStateGetInfo get_info{
		        .type = XR_TYPE_ACTION_STATE_GET_INFO,
		        .action = plots_toggle,
		};

		XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
		CHECK_XR(xrGetActionStateBoolean(session, &get_info, &state));

		if (state.currentState and state.changedSinceLastSync)
		{
			// Arbitrary transitions can happen from network commands
			// Ensure we can't have a set of 2 non interactable states
			if (is_gui_interactable())
				next_gui_status = stream_tab::hidden;
			else if (is_interactable(stored_gui_status))
				next_gui_status = stored_gui_status;
			else
				next_gui_status = stream_tab::applications;
		}
	}

	// Only time actual half-rate submissions. A full-rate runtime with
	// alternating discards must never feed its samples into the controller.
	const bool latch_half = fps_div == 2 and runtime_throttled and submitted_spacewarp and
	                        spacewarp->late_latch_enabled() and application::get_hmd_traits().late_latch_safety_us and
	                        panel_hz > 1.f and frame_state.predictedDisplayPeriod > 0 and
	                        (half_latch.panel_period or
	                         (real_display_period >= panel_period * 3 / 2 and real_display_period <= panel_period * 5 / 2));
	if (half_latch.panel_period != (latch_half ? panel_period : 0))
	{
		reset_late_latch();
		half_latch.panel_period = latch_half ? panel_period : 0;
		spdlog::info("Half-rate late latch: enabled={}, panel={}Hz, predicted period={}us", latch_half, panel_hz, frame_state.predictedDisplayPeriod / 1000);
	}

	late_latch_end_frame(
	        std::ranges::any_of(current_blit_handles, [](const auto & h) { return h and h->feedback.times_displayed >= 2; }),
	        skipped_frame);
}

void scenes::stream::exit()
{
	state_ = state::shutdown;
}

void scenes::stream::setup(const to_headset::video_stream_description & description)
{
	spdlog::info("setup, refresh rate {}", description.refresh_rate);
	session.set_refresh_rate(description.refresh_rate);

	battery & battery_monitor = application::get_battery_monitor();
	for (auto device: magic_enum::enum_values<battery::device>())
	{
		on_battery_update(device, battery_monitor.get_battery_status(device));
	}

	std::unique_lock lock(decoder_mutex);
	if (video_stream_description == description)
		return;
	spdlog::info("Creating decoders, size {}x{}", description.width, description.height);
	video_stream_description = description;

	for (const auto & [stream_index, item]: utils::enumerate(decoders))
	{
		item = accumulator_images{
		        .decoder = std::make_unique<shard_accumulator>(device, physical_device, instance, queue_family_index, description, weak_from_this(), stream_index),
		};
	}

	if (defoveator)
		defoveator->reset_pipelines();
	if (spacewarp)
		spacewarp->reset_history();
	if (flow_receiver)
		flow_receiver->reset();
	{
		std::unique_lock fl(frames_mutex);
		last_displayed_frame_index.reset();
	}
	spacewarp_discontinuity = true;
}

void scenes::stream::setup_reprojection_swapchain(uint32_t swapchain_width, uint32_t swapchain_height, bool foveation)
{
	assert(swapchain_width);
	assert(swapchain_height);
	device.waitIdle();
	spdlog::info("swapchain setup, refresh rate {}", video_stream_description->refresh_rate);
	session.set_refresh_rate(video_stream_description->refresh_rate);

	auto views = system.view_configuration_views(viewconfig);

	swapchain = xr::swapchain(
	        instance,
	        session,
	        device,
	        swapchain_format,
	        swapchain_width,
	        swapchain_height,
	        1,
	        views.size(),
	        foveation);
	spdlog::info(
	        "Created stream swapchain: {}x{}{}",
	        swapchain.width(),
	        swapchain.height(),
	        foveation ? " with eye-tracked foveation" : "");
	for (auto view: views)
	{
		if (swapchain.width() > view.maxImageRectWidth or swapchain.height() > view.maxImageRectHeight)
			spdlog::warn("Swapchain size larger than maximum {}x{}", view.maxImageRectWidth, view.maxImageRectHeight);
	}

	spdlog::info("Initializing reprojector");
	vk::Extent2D extent = {(uint32_t)swapchain.width(), (uint32_t)swapchain.height()};

	defoveator.emplace(
	        device,
	        physical_device,
	        swapchain.images(),
	        extent,
	        swapchain.format());
}

void scenes::stream::ensure_swapchain(bool cropped, uint32_t width, uint32_t height)
{
	if (!swapchain or swapchain.width() < width or swapchain.height() < height or foveation_center.needs_swapchain_recreation(cropped))
	{
		try
		{
			setup_reprojection_swapchain(width, height, foveation_center.use_meta_swapchain(cropped));
			foveation_center.on_swapchain_recreated(cropped);
			spacewarp_discontinuity = true;
		}
		catch (std::exception & e)
		{
			spdlog::warn("failed to create swapchain");
		}
	}
	else
	{
		foveation_center.set_cropped(cropped);
	}
}

void scenes::stream::update_spacewarp_gpu_boost(bool enable)
{
	if (not application::get_config().high_power_mode)
		enable = false;
	if (enable == spacewarp_gpu_boost_active)
		return;
	spacewarp_gpu_boost_active = enable;
	const XrPerfSettingsLevelEXT level =
	        enable ? XR_PERF_SETTINGS_LEVEL_BOOST_EXT : XR_PERF_SETTINGS_LEVEL_SUSTAINED_HIGH_EXT;
	session.set_performance_level(XR_PERF_SETTINGS_DOMAIN_GPU_EXT, level);
	spdlog::info("XR_FB_space_warp GPU performance level: {}", enable ? "BOOST" : "SUSTAINED_HIGH");
}

void scenes::stream::ensure_spacewarp(bool enable)
{
	if (enable)
	{
		if (not spacewarp and not spacewarp_init_failed)
		{
			try
			{
				spacewarp.emplace(instance, system, session, device, physical_device);
				spacewarp_discontinuity = true;
			}
			catch (std::exception & e)
			{
				spdlog::error("Disabling XR_FB_space_warp: {}", e.what());
				spacewarp_init_failed = true;
			}
		}
	}
	else if (spacewarp)
	{
		update_spacewarp_gpu_boost(false);
		spacewarp.reset();
		if (flow_receiver)
			flow_receiver->reset();
		spacewarp_discontinuity = true;
	}
}

scene::meta & scenes::stream::get_meta_scene()
{
	static meta m{
	        .name = "Stream",
	        .actions = {
	                {"left_aim", XR_ACTION_TYPE_POSE_INPUT},
	                {"left_trigger", XR_ACTION_TYPE_FLOAT_INPUT},
	                {"left_squeeze", XR_ACTION_TYPE_FLOAT_INPUT},
	                {"left_scroll", XR_ACTION_TYPE_VECTOR2F_INPUT},
	                {"left_haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT},
	                {"right_aim", XR_ACTION_TYPE_POSE_INPUT},
	                {"right_trigger", XR_ACTION_TYPE_FLOAT_INPUT},
	                {"right_squeeze", XR_ACTION_TYPE_FLOAT_INPUT},
	                {"right_scroll", XR_ACTION_TYPE_VECTOR2F_INPUT},
	                {"right_haptic", XR_ACTION_TYPE_VIBRATION_OUTPUT},

	                {"plots_toggle", XR_ACTION_TYPE_BOOLEAN_INPUT},
	                {"menu_toggle_1", XR_ACTION_TYPE_BOOLEAN_INPUT},
	                {"menu_toggle_2", XR_ACTION_TYPE_BOOLEAN_INPUT},
	                {"gamepad_mode_1", XR_ACTION_TYPE_BOOLEAN_INPUT},
	                {"gamepad_mode_2", XR_ACTION_TYPE_BOOLEAN_INPUT},

	                {"recenter_left", XR_ACTION_TYPE_BOOLEAN_INPUT},
	                {"recenter_right", XR_ACTION_TYPE_BOOLEAN_INPUT},
	                {"gui_distance_left", XR_ACTION_TYPE_FLOAT_INPUT},
	                {"gui_distance_right", XR_ACTION_TYPE_FLOAT_INPUT},

	                {"settings_adjust", XR_ACTION_TYPE_FLOAT_INPUT},
	                {"foveation_distance", XR_ACTION_TYPE_FLOAT_INPUT},
	                {"foveation_ok", XR_ACTION_TYPE_BOOLEAN_INPUT},
	                {"foveation_cancel", XR_ACTION_TYPE_BOOLEAN_INPUT},
	        },
	        .bindings = {
	                suggested_binding{
	                        {
	                                "/interaction_profiles/oculus/touch_controller",
	                                "/interaction_profiles/facebook/touch_controller_pro",
	                                "/interaction_profiles/meta/touch_pro_controller",
	                                "/interaction_profiles/meta/touch_controller_plus",
	                                "/interaction_profiles/meta/touch_plus_controller",
	                                "/interaction_profiles/bytedance/pico_neo3_controller",
	                                "/interaction_profiles/bytedance/pico4_controller",
	                                "/interaction_profiles/bytedance/pico4s_controller",
	                                "/interaction_profiles/yvr/touch_controller_yvr",
	                                "/interaction_profiles/htc/vive_focus3_controller",
	                                "/interaction_profiles/valve/frame_controller_valve",
	                        },
	                        {
	                                {"left_aim", "/user/hand/left/input/aim/pose"},
	                                {"left_trigger", "/user/hand/left/input/trigger/value"},
	                                {"left_squeeze", "/user/hand/left/input/squeeze/value"},
	                                {"left_scroll", "/user/hand/left/input/thumbstick"},
	                                {"left_haptic", "/user/hand/left/output/haptic"},
	                                {"right_aim", "/user/hand/right/input/aim/pose"},
	                                {"right_trigger", "/user/hand/right/input/trigger/value"},
	                                {"right_squeeze", "/user/hand/right/input/squeeze/value"},
	                                {"right_scroll", "/user/hand/right/input/thumbstick"},
	                                {"right_haptic", "/user/hand/right/output/haptic"},

	                                {"recenter_left", "/user/hand/left/input/squeeze/value"},
	                                {"recenter_right", "/user/hand/right/input/squeeze/value"},
	                                {"gui_distance_left", "/user/hand/left/input/thumbstick/y"},
	                                {"gui_distance_right", "/user/hand/right/input/thumbstick/y"},
	                                {"settings_adjust", "/user/hand/right/input/thumbstick/y"},
	                                {"foveation_distance", "/user/hand/left/input/thumbstick/y"},
	                                {"foveation_ok", "/user/hand/right/input/a/click"},
	                                {"foveation_cancel", "/user/hand/right/input/b/click"},

	                                {"plots_toggle", "/user/hand/left/input/thumbstick/click"},
	                                {"menu_toggle_1", "/user/hand/left/input/thumbstick/click"},
	                                {"menu_toggle_2", "/user/hand/right/input/thumbstick/click"},
	                        },
	                },
	                suggested_binding{
	                        {
	                                "/interaction_profiles/valve/frame_controller_valve",
	                        },
	                        {
	                                {"left_trigger", "/user/hand/left/input/bumper/click"},
	                                {"right_trigger", "/user/hand/right/input/bumper/click"},

	                                {"gamepad_mode_1", "/user/hand/left/input/squeeze/click"},
	                                {"gamepad_mode_2", "/user/hand/right/input/squeeze/click"},
	                        },
	                },
	                suggested_binding{
	                        {
	                                "/interaction_profiles/khr/simple_controller",
	                        },
	                        {},
	                },
	        },
	};

	return m;
}

std::optional<std::string> scenes::stream::pop_stream_error()
{
	auto queue = stream_error_queue.lock();
	if (queue->empty())
		return std::nullopt;

	auto err = std::make_optional(queue->front());
	queue->pop();

	return err;
}

void scenes::stream::on_xr_event(const xr::event & event)
{
	// dynamic_object_tracker and spatial_anchor ignore anything that isn't
	// theirs, so it's simplest to just forward every event unconditionally
	session.get_keyboard_passthrough().handle_event(reinterpret_cast<const XrEventDataBaseHeader &>(event.header));

	switch (event.header.type)
	{
		case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING:
			spacewarp_discontinuity = true;
			if (event.space_changed_pending.referenceSpaceType == XrReferenceSpaceType::XR_REFERENCE_SPACE_TYPE_LOCAL)
				recenter_requested = true;
			break;
		case XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB:
			panel_refresh_rate = event.refresh_rate_changed.toDisplayRefreshRate;
			if (active_fps_divider > 1)
			{
				runtime_half_rate_streak = 0;
				last_runtime_throttled = false;
				reset_late_latch();
			}
			network_session->send_control(from_headset::refresh_rate_changed{
			        .from = event.refresh_rate_changed.fromDisplayRefreshRate,
			        .to = event.refresh_rate_changed.toDisplayRefreshRate,
			});
			break;
		case XR_TYPE_EVENT_DATA_VISIBILITY_MASK_CHANGED_KHR:
			network_session->send_control(from_headset::visibility_mask_changed{
			        .data = get_visibility_mask(instance, session, event.visibility_mask_changed.viewIndex),
			        .view_index = uint8_t(event.visibility_mask_changed.viewIndex),
			});
			break;
		case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED:
			// Override session state if the GUI is interactable
			if (event.state_changed.state == XR_SESSION_STATE_FOCUSED and is_gui_interactable())
				network_session->send_control(from_headset::session_state_changed{
				        .state = XR_SESSION_STATE_VISIBLE,
				});
			else
				network_session->send_control(from_headset::session_state_changed{
				        .state = event.state_changed.state,
				});
			break;
		case XR_TYPE_EVENT_DATA_USER_PRESENCE_CHANGED_EXT:
			network_session->send_control(from_headset::user_presence_changed{
			        .present = (bool)event.user_presence_changed.isUserPresent,
			        .change_time = instance.now(),
			});
			break;
		case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED:
			on_interaction_profile_changed(event.interaction_profile_changed);
			break;
		default:
			break;
	}
}

void scenes::stream::on_battery_update(battery::device device, const battery::battery_status & battery)
{
	device_id id = [&] {
		switch (device)
		{
			case battery::device::head:
				return device_id::HEAD;
			case battery::device::left_controller:
				return device_id::LEFT_CONTROLLER;
			case battery::device::right_controller:
				return device_id::RIGHT_CONTROLLER;
			case battery::device::gamepad:
				return device_id::GAMEPAD;
			default:
				assert(false);
				__builtin_unreachable();
		}
	}();
	network_session->send_control(from_headset::battery{
	        .device = id,
	        .charge = battery.charge,
	        .charging = battery.charging,
	});
}

bool scenes::stream::forward_hid_input(from_headset::hid::input_t packet, bool device_enabled)
{
	// hid_forwarding is whether the server permits it; device_enabled is the headset toggle.
	if (not hid_forwarding or not device_enabled)
		return false;
	network_session->send_control(from_headset::hid::input{packet});
	return true;
}

bool scenes::stream::on_input_key_down(uint8_t key_code)
{
	return forward_hid_input(from_headset::hid::key_down{key_code}, application::get_config().forward_keyboard);
}
bool scenes::stream::on_input_key_up(uint8_t key_code)
{
	return forward_hid_input(from_headset::hid::key_up{key_code}, application::get_config().forward_keyboard);
}
bool scenes::stream::on_input_mouse_move(float x, float y)
{
	return forward_hid_input(from_headset::hid::mouse_move{x, y}, application::get_config().forward_mouse);
}
bool scenes::stream::on_input_button_down(uint8_t button)
{
	return forward_hid_input(from_headset::hid::button_down{button}, application::get_config().forward_mouse);
}
bool scenes::stream::on_input_button_up(uint8_t button)
{
	return forward_hid_input(from_headset::hid::button_up{button}, application::get_config().forward_mouse);
}
bool scenes::stream::on_input_scroll(float h, float v)
{
	return forward_hid_input(from_headset::hid::mouse_scroll{h, v}, application::get_config().forward_mouse);
}
