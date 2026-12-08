/*
 * WiVRn VR streaming
 * Copyright (C) 2024  galister <galister@librevr.org>
 * Copyright (C) 2025  Patrick Nicolas <patricknicolas@laposte.net>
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

#include "foveation.h"

#include "util/u_logging.h"
#include "utils/wivrn_vk_bundle.h"
#include "vk/specialization_constants.h"
#include "wivrn_packets.h"

#include "xrt/xrt_defines.h"
#include "xrt/xrt_limits.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <ranges>
#include <string_view>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vulkan/vulkan_raii.hpp>
#include <vulkan/vulkan_structs.hpp>
#include <openxr/openxr.h>

#define RENDER_FOVEATION_BUFFER_DIMENSIONS (4096 + 1)

namespace
{
struct ubo_data
{
	uint32_t x[XRT_MAX_VIEWS * RENDER_FOVEATION_BUFFER_DIMENSIONS];
	uint32_t y[XRT_MAX_VIEWS * RENDER_FOVEATION_BUFFER_DIMENSIONS];
};

vk::raii::Sampler make_sampler(wivrn::vk_bundle & vk)
{
	vk::raii::Sampler res(
	        vk.device,
	        vk::SamplerCreateInfo{
	                .magFilter = vk::Filter::eLinear,
	                .minFilter = vk::Filter::eLinear,
	                .mipmapMode = vk::SamplerMipmapMode::eLinear,
	                .addressModeU = vk::SamplerAddressMode::eClampToBorder,
	                .addressModeV = vk::SamplerAddressMode::eClampToBorder,
	                .addressModeW = vk::SamplerAddressMode::eClampToBorder,
	                .borderColor = vk::BorderColor::eFloatOpaqueBlack,
	        });
	vk.name(res, "foveation sampler");
	return res;
}

vk::raii::DescriptorSetLayout make_ds_layout(wivrn::vk_bundle & vk)
{
	std::array bindings{
	        vk::DescriptorSetLayoutBinding{
	                .binding = 0,
	                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
	                .descriptorCount = 2,
	                .stageFlags = vk::ShaderStageFlagBits::eCompute,
	        },
	        vk::DescriptorSetLayoutBinding{
	                .binding = 1,
	                .descriptorType = vk::DescriptorType::eStorageBuffer,
	                .descriptorCount = 1,
	                .stageFlags = vk::ShaderStageFlagBits::eCompute,
	        },
	        vk::DescriptorSetLayoutBinding{
	                .binding = 2,
	                .descriptorType = vk::DescriptorType::eStorageImage,
	                .descriptorCount = 1,
	                .stageFlags = vk::ShaderStageFlagBits::eCompute,
	        },
	        vk::DescriptorSetLayoutBinding{
	                .binding = 3,
	                .descriptorType = vk::DescriptorType::eStorageImage,
	                .descriptorCount = 1,
	                .stageFlags = vk::ShaderStageFlagBits::eCompute,
	        },
	};
	vk::raii::DescriptorSetLayout res{
	        vk.device,
	        vk::DescriptorSetLayoutCreateInfo{
	                .bindingCount = bindings.size(),
	                .pBindings = bindings.data(),
	        },
	};
	vk.name(*res, "foveation descriptor set layout");
	return res;
}

vk::raii::PipelineLayout make_layout(wivrn::vk_bundle & vk, vk::DescriptorSetLayout ds_layout)
{
	vk::raii::PipelineLayout res(vk.device,
	                             vk::PipelineLayoutCreateInfo{
	                                     .setLayoutCount = 1,
	                                     .pSetLayouts = &ds_layout,
	                             });
	vk.name(*res, "foveation pipeline layout");
	return res;
}

std::array<vk::raii::Pipeline, 2> make_pipelines(wivrn::vk_bundle & vk, vk::PipelineLayout layout, int32_t alpha_width)
{
	auto shader = vk.load_shader("foveation");
	auto spc = make_specialization_constants(alpha_width);
	std::array res{
	        vk::raii::Pipeline{
	                vk.device,
	                nullptr,
	                vk::ComputePipelineCreateInfo{
	                        .stage = {
	                                .stage = vk::ShaderStageFlagBits::eCompute,
	                                .module = *shader,
	                                .pName = "main",
	                        },
	                        .layout = layout,
	                },
	        },
	        vk::raii::Pipeline{
	                vk.device,
	                nullptr,
	                vk::ComputePipelineCreateInfo{
	                        .stage = {
	                                .stage = vk::ShaderStageFlagBits::eCompute,
	                                .module = *shader,
	                                .pName = "main",
	                                .pSpecializationInfo = spc,
	                        },
	                        .layout = layout,
	                },
	        },
	};
	vk.name(*res[0], "foveation pipeline");
	vk.name(*res[1], "foveation+alpha pipeline");
	return res;
}

vk::raii::DescriptorPool make_ds_pool(wivrn::vk_bundle & vk)
{
	std::array pool_sizes{
	        vk::DescriptorPoolSize{
	                .type = vk::DescriptorType::eCombinedImageSampler,
	                .descriptorCount = 2,
	        },
	        vk::DescriptorPoolSize{
	                .type = vk::DescriptorType::eStorageImage,
	                .descriptorCount = 2,
	        },
	        vk::DescriptorPoolSize{
	                .type = vk::DescriptorType::eStorageBuffer,
	                .descriptorCount = 1,
	        },
	};
	vk::raii::DescriptorPool res{
	        vk.device,
	        vk::DescriptorPoolCreateInfo{
	                .maxSets = 5,
	                .poolSizeCount = pool_sizes.size(),
	                .pPoolSizes = pool_sizes.data(),
	        },
	};
	vk.name(*res, "foveation descriptor pool");
	return res;
}
uint32_t divide_and_round_up(uint32_t a, uint32_t b)
{
	return (a + (b - 1)) / b;
}

} // namespace

// a, b: parameters computed by solve_foveation
// λ: pixel ratio between full size and foveated image (in range ]0,1[)
// c: coordinates in -1,1 range of the full size image where pixel ratio must be 1:1
// x: coordinates in -1,1 range of the foveated image
// result: full size image coordinates in -1,1 range
static double defoveate(double a, double b, double λ, double c, double x)
{
	// In order to save encoding, transmit and decoding time, only a portion of the image is encoded in full resolution.
	// on each axis, foveated coordinates are defined by the following formula.
	return λ / a * tan(a * x + b) + c;
	// a and b are defined such as:
	// edges of the image are not moved
	// f(-1) = -1
	// f( 1) =  1
	// the function also enforces pixel ratio 1:1 at fovea
	// df⁻¹(x)/dx = 1/scale for x = c

	// We then ensure that source and destination pixel grids match by
	// rounding to integer pixel ratios: 1:1, 1:2 etc.
	// Finally, pixel spans are sorted so that we only have increasing
	// ratios going out from the center.
}

static std::tuple<float, float> solve_foveation(float λ, float c)
{
	// Compute a and b for the foveation function such that:
	//   foveate(a, b, scale, c, -1) = -1   (eq. 1)
	//   foveate(a, b, scale, c,  1) =  1   (eq. 2)
	//
	// Use eq. 2 to express a as function of b, then replace in eq. 1
	// equation that needs to be null is:
	auto b = [λ, c](double a) { return atan(a * (1 - c) / λ) - a; };
	auto eq = [λ, c](double a) { return atan(a * (1 - c) / λ) + atan(a * (1 + c) / λ) - 2 * a; }; // (eq. 3)

	// function starts positive, reaches a maximum then decreases to -∞
	double a0 = 0;
	// Find a negative value by computing eq(2^n)
	double a1 = 1;
	while (eq(a1) > 0)
		a1 *= 2;

	// last computed values for f(a0) and f(a1)
	std::optional<double> f_a0;
	double f_a1 = eq(a1);

	int n = 0;
	double a = 0;
	while (std::abs(a1 - a0) > 0.0000001 && n++ < 100)
	{
		if (not f_a0)
		{
			// use binary search
			a = 0.5 * (a0 + a1);
			double val = eq(a);
			if (val > 0)
			{
				a0 = a;
				f_a0 = val;
			}
			else
			{
				a1 = a;
				f_a1 = val;
			}
		}
		else
		{
			// f(a1) is always defined
			// when f(a0) is defined, use secant method
			a = a1 - f_a1 * (a1 - a0) / (f_a1 - *f_a0);
			a0 = a1;
			a1 = a;
			f_a0 = f_a1;
			f_a1 = eq(a);
		}
	}

	return {a, b(a)};
}

static float angles_to_center(float e, float l, float r)
{
	e = tan(e);
	l = tan(l);
	r = tan(r);
	float res = std::clamp((e - l) / (r - l) * 2 - 1, -1.f, 1.f);
	// If the center isn't in the FoV, fallback to middle of image
	if (std::isnan(res))
		return 0;
	return res;
}

// Same conventions as the headset side (client/foveation.cpp)
static xrt_vec2 yaw_pitch(xrt_quat q)
{
	float sine_theta = std::clamp(-2.0f * (q.y * q.z - q.w * q.x), -1.0f, 1.0f);

	float pitch = std::asin(sine_theta);

	if (std::abs(sine_theta) > 0.99999f)
	{
		float scale = std::copysign(2.0, sine_theta);
		return {scale * std::atan2(-q.z, q.w), pitch};
	}

	return {
	        std::atan2(2.0f * (q.x * q.z + q.w * q.y),
	                   q.w * q.w - q.x * q.x - q.y * q.y + q.z * q.z),
	        pitch};
}

static float convergence_angle(float distance, float eye_x, float gaze_yaw)
{
	float target_x = distance * std::sin(gaze_yaw);
	float target_z = distance * std::cos(gaze_yaw);

	return std::atan2(target_x - eye_x, target_z);
}

static void fill_param_2d(
        float c,
        size_t foveated_dim,
        size_t source_dim,
        std::vector<uint16_t> & out)
{
	float scale = float(foveated_dim) / source_dim;
	auto [a, b] = solve_foveation(scale, c);

	uint16_t last = 0;
	std::vector<uint16_t> left; // index 0: 1:1 ratio, then 2:1 etc.
	std::vector<uint16_t> right;
	for (size_t i = 1; i < foveated_dim; ++i)
	{
		double u = (i * 2.) / foveated_dim - 1;
		auto f = defoveate(a, b, scale, c, u);
		uint16_t n = std::clamp<uint16_t>((f * 0.5 + 0.5) * source_dim + 0.5, 0, source_dim);
		assert(n > last);
		size_t count = n - last;
		auto & vec = u < c ? left : right;
		if (count > vec.size())
			vec.resize(count);
		vec[count - 1]++;
		last = n;
	}
	assert(last < source_dim);
	size_t count = source_dim - last;
	if (count > right.size())
		right.resize(count);
	right[count - 1]++;

	count = std::max(left.size(), right.size());
	out.clear();
	out.resize(count - left.size());
	out.insert(out.end(), left.rbegin(), left.rend());
	if (not right.empty())
		out.back() += right.front();
	if (right.size() > 1)
		out.insert(out.end(), right.begin() + 1, right.end());
	out.resize(count * 2 - 1);
}

namespace wivrn
{

// GAZ2 v1 lock-free shared-memory gaze exporter (64 bytes, ABI-compatible with
// dxvk-steam-frame-dfr's gaze_bridge::SharedGaze).
struct foveation::gaze_shm_writer
{
	struct alignas(4) gaz2_packet
	{
		uint32_t words[16];
	};
	static_assert(sizeof(gaz2_packet) == 64);
	static_assert(__atomic_always_lock_free(sizeof(uint32_t), nullptr));

	static constexpr uint32_t magic = 0x325a4147u; // "GAZ2"
	static constexpr uint32_t version = 1u;

	int fd = -1;
	gaz2_packet * mem = nullptr;

	gaze_shm_writer()
	{
		const char * env_path = std::getenv("WIVRN_GAZE_SHM_PATH");
		if (env_path and (std::string_view(env_path) == "0" or std::string_view(env_path) == "off"))
			return;

		const char * path = (env_path and *env_path) ? env_path : "/dev/shm/vrchat_dfr_gaze";
		fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
		if (fd < 0)
		{
			U_LOG_W("GAZ2 gaze export: cannot open %s: %s", path, std::strerror(errno));
			return;
		}

		struct stat st{};
		if (fstat(fd, &st) != 0 or not S_ISREG(st.st_mode) or st.st_uid != getuid())
		{
			U_LOG_W("GAZ2 gaze export: untrusted file %s, disabled", path);
			close(fd);
			fd = -1;
			return;
		}

		if (flock(fd, LOCK_EX | LOCK_NB) != 0)
		{
			U_LOG_W("GAZ2 gaze export: %s locked by another writer, disabled", path);
			close(fd);
			fd = -1;
			return;
		}

		if (st.st_size != off_t(sizeof(gaz2_packet)) and ftruncate(fd, sizeof(gaz2_packet)) != 0)
		{
			U_LOG_W("GAZ2 gaze export: cannot size %s: %s", path, std::strerror(errno));
			close(fd);
			fd = -1;
			return;
		}

		void * addr = mmap(nullptr, sizeof(gaz2_packet), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (addr == MAP_FAILED)
		{
			U_LOG_W("GAZ2 gaze export: cannot map %s: %s", path, std::strerror(errno));
			close(fd);
			fd = -1;
			return;
		}

		mem = static_cast<gaz2_packet *>(addr);
		publish(false, {0.5f, 0.5f}, {0.5f, 0.5f});
		U_LOG_I("GAZ2 gaze export active: %s", path);
	}

	gaze_shm_writer(const gaze_shm_writer &) = delete;
	gaze_shm_writer & operator=(const gaze_shm_writer &) = delete;

	void publish(bool valid, std::array<float, 2> u, std::array<float, 2> v)
	{
		if (not mem)
			return;

		auto load = [](const uint32_t * p) { return __atomic_load_n(p, __ATOMIC_SEQ_CST); };
		auto store = [](uint32_t * p, uint32_t n) { __atomic_store_n(p, n, __ATOMIC_SEQ_CST); };
		auto bits = [](float f) {
			uint32_t n;
			std::memcpy(&n, &f, sizeof(n));
			return n;
		};

		const uint32_t seq = (load(&mem->words[3]) + 1u) | 1u;
		store(&mem->words[3], seq);
		store(&mem->words[0], magic);
		store(&mem->words[1], version);
		store(&mem->words[2], uint32_t(sizeof(gaz2_packet)));
		store(&mem->words[4], valid ? 1u : 0u);
		for (size_t eye = 0; eye < 2; ++eye)
		{
			store(&mem->words[5 + eye], bits(u[eye]));
			store(&mem->words[7 + eye], bits(v[eye]));
		}
		for (size_t i = 9; i < 16; ++i)
			store(&mem->words[i], 0u);
		store(&mem->words[3], seq + 1u);
	}

	~gaze_shm_writer()
	{
		if (mem)
		{
			publish(false, {0.5f, 0.5f}, {0.5f, 0.5f});
			munmap(mem, sizeof(gaz2_packet));
		}
		if (fd >= 0)
			close(fd);
	}
};

void foveation::publish_gaze_locked(const std::array<xrt_fov, 2> & fovs)
{
	if (not gaze_shm)
		return;

	bool valid = false;
	std::array<XrVector2f, 2> angles{};
	if (external_angles)
	{
		angles = *external_angles;
		valid = true;
	}
	else if (headset_eye_gaze)
	{
		angles = foveation_angles;
		valid = true;
	}

	std::array<float, 2> u{0.5f, 0.5f};
	std::array<float, 2> v{0.5f, 0.5f};

	if (valid)
	{
		for (size_t i = 0; i < 2; ++i)
		{
			const auto & fov = fovs[i];
			if (not(fov.angle_right > fov.angle_left and fov.angle_up > fov.angle_down))
			{
				valid = false;
				break;
			}
			const float cx = angles_to_center(angles[i].x, fov.angle_left, fov.angle_right);
			const float cy = angles_to_center(angles[i].y, fov.angle_up, fov.angle_down);
			u[i] = std::clamp((cx + 1.f) * 0.5f, 0.f, 1.f);
			v[i] = std::clamp((cy + 1.f) * 0.5f, 0.f, 1.f);
			if (not std::isfinite(u[i]) or not std::isfinite(v[i]))
			{
				valid = false;
				break;
			}
		}
	}

	if (not valid)
	{
		u = {0.5f, 0.5f};
		v = {0.5f, 0.5f};
	}

	gaze_shm->publish(valid, u, v);
}

void foveation::compute_params()
{
	for (size_t i = 0; i < 2; ++i)
	{
		const auto & fov = last.fovs[i];

		size_t extent_w = std::abs(last.src[i].extent.w);
		if (foveated_size.width < extent_w)
		{
			const float center = angles_to_center(last.foveation_angles[i].x, fov.angle_left, fov.angle_right);
			fill_param_2d(center, foveated_size.width, extent_w, params[i].x);
		}
		else
			params[i].x = {uint16_t(extent_w)};

		size_t extent_h = std::abs(last.src[i].extent.h);
		if (foveated_size.height < extent_h)
		{
			const float center = angles_to_center(last.foveation_angles[i].y, fov.angle_up, fov.angle_down);
			fill_param_2d(center, foveated_size.height, extent_h, params[i].y);
		}
		else
			params[i].y = {uint16_t(extent_h)};
	}
}

foveation::foveation(wivrn::vk_bundle & bundle, vk::Extent3D foveated_size, bool headset_eye_gaze) :
        foveated_size(foveated_size),
        headset_eye_gaze(headset_eye_gaze),
        gaze_shm(std::make_unique<gaze_shm_writer>()),
        gpu_buffer(
                bundle.device,
                {
                        .size = sizeof(ubo_data),
                        .usage = vk::BufferUsageFlagBits::eTransferDst | vk::BufferUsageFlagBits::eStorageBuffer,
                },
                VmaAllocationCreateInfo{
                        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT,
                        .usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
                },
                "foveation storage buffer"),
        sampler(make_sampler(bundle)),
        ds_layout(make_ds_layout(bundle)),
        layout(make_layout(bundle, ds_layout)),
        pipeline(make_pipelines(bundle, layout, foveated_size.width / 2)),
        descriptor_pool(make_ds_pool(bundle)),
        descriptor_set(bundle.device.allocateDescriptorSets(vk::DescriptorSetAllocateInfo{
                .descriptorPool = descriptor_pool,
                .descriptorSetCount = 1,
                .pSetLayouts = &*ds_layout,
        })[0]
                               .release())
{
	bundle.name(descriptor_set, "foveation descriptor set");
}

foveation::~foveation() = default;

void foveation::update_foveation(const from_headset::foveation & packet)
{
	std::lock_guard lock(mutex);
	foveation_angles = packet.angles;
	if (headset_eye_gaze and not external_angles and have_fovs)
		publish_gaze_locked(current_fovs);
}

void foveation::update_eye_positions(const from_headset::tracking & tracking)
{
	if (not(tracking.view_flags & XR_VIEW_STATE_POSITION_VALID_BIT))
		return;

	std::lock_guard lock(mutex);
	eye_x[0] = tracking.views[0].pose.position.x;
	eye_x[1] = tracking.views[1].pose.position.x;
}

void foveation::set_external_gaze(const xrt_quat & q)
{
	std::lock_guard lock(mutex);
	if (q.x == 0 and q.y == 0 and q.z == 0 and q.w == 0)
	{
		external_angles.reset();
		if (have_fovs)
			publish_gaze_locked(current_fovs);
		return;
	}

	// Converge at 1 m, as the headset does for its own eye gaze
	auto e = yaw_pitch(q);
	auto & angles = external_angles.emplace();
	for (size_t i = 0; i < 2; ++i)
		angles[i] = {convergence_angle(1, eye_x[i], -e.x), e.y};
	if (have_fovs)
		publish_gaze_locked(current_fovs);
}

static void fill_ubo(
        std::span<uint32_t> ubo,
        const std::vector<uint16_t> & params,
        bool flip,
        size_t offset,
        size_t size,
        [[maybe_unused]] int count)
{
	assert(params.size() % 2 == 1);
	const int n_ratio = (params.size() - 1) / 2;
	ubo[0] = offset;
	if (flip)
		ubo[0] += size;
	for (auto [i, n]: std::ranges::enumerate_view(params))
	{
		const int n_source = std::abs(n_ratio - int(i)) + 1;
		for (size_t j = 0; j < n; ++j)
		{
			assert(count > 0);
			if (flip)
				ubo[1] = ubo[0] - n_source;
			else
				ubo[1] = ubo[0] + n_source;
			ubo = ubo.subspan(1);
			--count;
		}
	}
	if (not ubo.empty())
		std::ranges::fill(ubo, ubo[0]);
}

template <typename T>
static bool operator==(const T & a, const T & b)
{
	static_assert(std::has_unique_object_representations_v<T>);
	return std::memcmp(&a, &b, sizeof(T)) == 0;
}
static bool operator==(const xrt_fov & a, const xrt_fov & b)
{
	return a.angle_left == b.angle_left and a.angle_right == b.angle_right and a.angle_up == b.angle_up and a.angle_down == b.angle_down;
}
void foveation::update_ubo(
        vk::raii::CommandBuffer & cmd,
        bool flip_y,
        std::array<xrt_rect, 2> src_rect,
        std::array<xrt_fov, 2> src_fov)
{
	// Check if the last value is still valid
	std::lock_guard lock(mutex);
	if (src_fov[0].angle_right > src_fov[0].angle_left and
	    src_fov[0].angle_up > src_fov[0].angle_down and
	    src_fov[1].angle_right > src_fov[1].angle_left and
	    src_fov[1].angle_up > src_fov[1].angle_down)
	{
		current_fovs = src_fov;
		have_fovs = true;
		publish_gaze_locked(current_fovs);
	}
	const auto & angles = external_angles ? *external_angles : foveation_angles;
	if (last.flip_y == flip_y and
	    last.src[0] == src_rect[0] and
	    last.src[1] == src_rect[1] and
	    last.fovs[0] == src_fov[0] and
	    last.fovs[1] == src_fov[1] and
	    last.foveation_angles[0].x == angles[0].x and
	    last.foveation_angles[0].y == angles[0].y and
	    last.foveation_angles[1].x == angles[1].x and
	    last.foveation_angles[1].y == angles[1].y)
		return;

	last = {
	        .flip_y = flip_y,
	        .src = {src_rect[0], src_rect[1]},
	        .fovs = {src_fov[0], src_fov[1]},
	        .foveation_angles = angles,
	};

	compute_params();

	ubo_data ubo;
	for (size_t view = 0; view < 2; ++view)
	{
		bool flip = false;
		size_t offset, extent;

		if (src_rect[view].extent.w < 0)
		{
			flip = true;
			offset = src_rect[view].offset.w + src_rect[view].extent.w;
			extent = -src_rect[view].extent.w;
		}
		else
		{
			offset = src_rect[view].offset.w;
			extent = src_rect[view].extent.w;
		}
		fill_ubo(std::span(ubo.x + view * RENDER_FOVEATION_BUFFER_DIMENSIONS, RENDER_FOVEATION_BUFFER_DIMENSIONS),
		         params[view].x,
		         flip,
		         offset,
		         extent,
		         foveated_size.width);

		if (src_rect[view].extent.h < 0)
		{
			flip = not flip_y;
			offset = src_rect[view].offset.h + src_rect[view].extent.h;
			extent = -src_rect[view].extent.h;
		}
		else
		{
			flip = flip_y;
			offset = src_rect[view].offset.h;
			extent = src_rect[view].extent.h;
		}
		fill_ubo(std::span(ubo.y + view * RENDER_FOVEATION_BUFFER_DIMENSIONS, RENDER_FOVEATION_BUFFER_DIMENSIONS),
		         params[view].y,
		         flip,
		         offset,
		         extent,
		         foveated_size.height);
	}
	vmaCopyMemoryToAllocation(vk_allocator::instance(), &ubo, gpu_buffer, 0, sizeof(ubo));
	std::memcpy(gpu_buffer.data<ubo_data>(), &ubo, sizeof(ubo));
}

std::array<to_headset::foveation_parameter, 2> foveation::foveate(
        vk::raii::Device & device,
        vk::raii::CommandBuffer & cmd,
        vk::ImageView y,
        vk::ImageView cbcr,
        bool flip_y,
        std::array<vk::ImageView, 2> src,
        std::array<xrt_rect, 2> src_rect,
        std::array<xrt_fov, 2> src_fov,
        bool alpha)
{
	update_ubo(cmd, flip_y, src_rect, src_fov);

	std::array src_image_info{
	        vk::DescriptorImageInfo{
	                .sampler = *sampler,
	                .imageView = src[0],
	                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
	        },
	        vk::DescriptorImageInfo{
	                .sampler = *sampler,
	                .imageView = src[1],
	                .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
	        },
	};

	vk::DescriptorBufferInfo ubo_info{
	        .buffer = gpu_buffer,
	        .range = vk::WholeSize,
	};

	vk::DescriptorImageInfo y_info{
	        .imageView = y,
	        .imageLayout = vk::ImageLayout::eGeneral,
	};
	vk::DescriptorImageInfo cbcr_info{
	        .imageView = cbcr,
	        .imageLayout = vk::ImageLayout::eGeneral,
	};

	std::array writes = {
	        vk::WriteDescriptorSet{
	                .dstSet = descriptor_set,
	                .dstBinding = 0,
	                .descriptorCount = src_image_info.size(),
	                .descriptorType = vk::DescriptorType::eCombinedImageSampler,
	                .pImageInfo = src_image_info.data(),
	        },
	        vk::WriteDescriptorSet{
	                .dstSet = descriptor_set,
	                .dstBinding = 1,
	                .descriptorCount = 1,
	                .descriptorType = vk::DescriptorType::eStorageBuffer,
	                .pBufferInfo = &ubo_info,
	        },
	        vk::WriteDescriptorSet{
	                .dstSet = descriptor_set,
	                .dstBinding = 2,
	                .descriptorCount = 1,
	                .descriptorType = vk::DescriptorType::eStorageImage,
	                .pImageInfo = &y_info,
	        },
	        vk::WriteDescriptorSet{
	                .dstSet = descriptor_set,
	                .dstBinding = 3,
	                .descriptorCount = 1,
	                .descriptorType = vk::DescriptorType::eStorageImage,
	                .pImageInfo = &cbcr_info,
	        },
	};

	device.updateDescriptorSets(writes, {});

	cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *pipeline[alpha]);
	cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *layout, 0, descriptor_set, {});
	cmd.dispatch(divide_and_round_up(foveated_size.width, 8),
	             divide_and_round_up(foveated_size.height, 8),
	             2);

	return params;
}
} // namespace wivrn
