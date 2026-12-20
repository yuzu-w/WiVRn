/*
 * WiVRn VR streaming - Stage 4b.1 offline test for the FFX optical flow port (residual_flow).
 *
 * Synthetic frames are uploaded as the "eye images", then run through the same
 * record_luma() + submit() path as the compositor:
 *   eye 0: the whole image moves by (+dx, +dy) between frames
 *   eye 1: static background, a square moves by (+sx, +sy)
 * Expected flow (pos_prev = pos_cur + v): v = -(motion).
 *
 * Usage: test_residual_flow [width height]   (default 1000x1080, plus a 4128x4324 timing run)
 */

#include "compositor/residual_flow.h"
#include "utils/wivrn_vk_bundle.h"

#include <algorithm>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <vector>

using namespace wivrn;

namespace
{

struct test_image
{
	image_allocation image;
	vk::raii::ImageView view = nullptr;
};

// Smooth random texture with features at several scales
std::vector<float> make_texture(uint32_t w, uint32_t h, uint32_t seed)
{
	std::mt19937 rng(seed);
	std::vector<float> img(size_t(w) * h, 0.f);
	for (int octave = 0; octave < 5; ++octave)
	{
		const uint32_t cell = 64u >> octave;
		const uint32_t gw = w / cell + 2, gh = h / cell + 2;
		std::vector<float> grid(size_t(gw) * gh);
		std::uniform_real_distribution<float> d(0, 1);
		for (auto & g: grid)
			g = d(rng);
		const float amp = 0.5f / (1 << octave) + 0.05f;
		for (uint32_t y = 0; y < h; ++y)
			for (uint32_t x = 0; x < w; ++x)
			{
				const float fx = float(x) / cell, fy = float(y) / cell;
				const uint32_t ix = fx, iy = fy;
				const float tx = fx - ix, ty = fy - iy;
				auto at = [&](uint32_t a, uint32_t b) { return grid[size_t(b) * gw + a]; };
				const float v = (at(ix, iy) * (1 - tx) + at(ix + 1, iy) * tx) * (1 - ty) +
				                (at(ix, iy + 1) * (1 - tx) + at(ix + 1, iy + 1) * tx) * ty;
				img[size_t(y) * w + x] += amp * v;
			}
	}
	for (auto & v: img)
		v = std::clamp(v / 1.3f, 0.f, 1.f);
	return img;
}

// Sample with integer shift, clamped
float at(const std::vector<float> & img, uint32_t w, uint32_t h, int x, int y)
{
	x = std::clamp(x, 0, int(w) - 1);
	y = std::clamp(y, 0, int(h) - 1);
	return img[size_t(y) * w + x];
}

struct frame_spec
{
	int global_dx, global_dy;             // eye 0 offset of the content
	int square_x, square_y;               // eye 1 square top-left
};

constexpr int square_size = 256;

void render(uint32_t w, uint32_t h, const std::vector<float> & bg0, const std::vector<float> & bg1, const std::vector<float> & fg, const frame_spec & f, uint8_t * out /* 2 eyes RGBA */)
{
	for (uint32_t y = 0; y < h; ++y)
		for (uint32_t x = 0; x < w; ++x)
		{
			// eye 0: content(x) = bg0(x - dx)
			float v0 = at(bg0, w, h, int(x) - f.global_dx, int(y) - f.global_dy);
			float v1 = at(bg1, w, h, x, y);
			const int sx = int(x) - f.square_x, sy = int(y) - f.square_y;
			if (sx >= 0 and sy >= 0 and sx < square_size and sy < square_size)
				v1 = at(fg, w, h, sx, sy);
			// The images are sRGB: store the value as-is (the luma pass re-encodes)
			uint8_t * p0 = out + (size_t(y) * w + x) * 4;
			uint8_t * p1 = out + (size_t(w) * h + size_t(y) * w + x) * 4;
			p0[0] = p0[1] = p0[2] = uint8_t(v0 * 255 + 0.5f);
			p1[0] = p1[1] = p1[2] = uint8_t(v1 * 255 + 0.5f);
			p0[3] = p1[3] = 255;
		}
}

struct stats
{
	double mean_x = 0, mean_y = 0;
	double frac_exact = 0;
	size_t n = 0;
};

// Flow statistics over blocks fully inside [x0,x1)x[y0,y1) (luma pixels)
stats region_stats(const residual_flow::result & r, int eye, int x0, int y0, int x1, int y1, int ex, int ey)
{
	stats s;
	size_t exact = 0;
	for (uint32_t by = 0; by < r.height; ++by)
		for (uint32_t bx = 0; bx < r.width; ++bx)
		{
			const int px = bx * 8, py = by * 8;
			if (px < x0 or py < y0 or px + 8 > x1 or py + 8 > y1)
				continue;
			const int16_t * v = r.flow[eye] + 2 * (size_t(by) * r.width + bx);
			s.mean_x += v[0];
			s.mean_y += v[1];
			exact += (v[0] == ex and v[1] == ey);
			++s.n;
		}
	if (s.n)
	{
		s.mean_x /= s.n;
		s.mean_y /= s.n;
		s.frac_exact = double(exact) / s.n;
	}
	return s;
}

bool run(vk_bundle & vk, uint32_t w, uint32_t h, bool check, int iterations)
{
	std::printf("== %ux%u per eye\n", w, h);
	std::array<test_image, 2> src;
	for (auto & s: src)
	{
		s.image = image_allocation{
		        vk.device,
		        vk::ImageCreateInfo{
		                .imageType = vk::ImageType::e2D,
		                .format = vk::Format::eR8G8B8A8Srgb,
		                .extent = {w, h, 1},
		                .mipLevels = 1,
		                .arrayLayers = 1,
		                .samples = vk::SampleCountFlagBits::e1,
		                .tiling = vk::ImageTiling::eOptimal,
		                .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
		        },
		        VmaAllocationCreateInfo{.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE},
		        "test src",
		};
		s.view = vk::raii::ImageView(vk.device, vk::ImageViewCreateInfo{
		                                                .image = s.image,
		                                                .viewType = vk::ImageViewType::e2D,
		                                                .format = vk::Format::eR8G8B8A8Srgb,
		                                                .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1},
		                                        });
	}
	const size_t eye_bytes = size_t(w) * h * 4;
	buffer_allocation staging{
	        vk.device,
	        vk::BufferCreateInfo{.size = 2 * eye_bytes, .usage = vk::BufferUsageFlagBits::eTransferSrc},
	        VmaAllocationCreateInfo{
	                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
	                .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
	        },
	        "test staging",
	};

	vk::raii::CommandPool pool(vk.device, vk::CommandPoolCreateInfo{
	                                              .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
	                                              .queueFamilyIndex = vk.queue.family_index,
	                                      });
	auto cmd = std::move(vk.device.allocateCommandBuffers({.commandPool = *pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1})[0]);
	vk::raii::Semaphore sem(vk.device, vk::StructureChain{vk::SemaphoreCreateInfo{}, vk::SemaphoreTypeCreateInfo{.semaphoreType = vk::SemaphoreType::eTimeline}}.get());
	uint64_t sem_value = 0;

	residual_flow flow(vk, w, h);

	std::mutex m;
	struct saved
	{
		std::array<std::vector<int16_t>, 2> flow;
		std::array<std::vector<uint32_t>, 2> projection;
	};
	std::vector<std::pair<residual_flow::result, saved>> results;
	flow.set_result_callback([&](const residual_flow::result & r) {
		std::lock_guard lock(m);
		saved copy;
		for (int e = 0; e < 2; ++e)
		{
			copy.flow[e].assign(r.flow[e], r.flow[e] + 2 * size_t(r.width) * r.height);
			copy.projection[e].assign(r.projection[e], r.projection[e] + size_t(r.width) * r.height);
		}
		results.emplace_back(r, std::move(copy));
	});

	const auto bg0 = make_texture(w, h, 1);
	const auto bg1 = make_texture(w, h, 2);
	const auto fg = make_texture(w, h, 3);

	// Motion per frame
	constexpr int dx = 5, dy = -3; // eye 0
	constexpr int sx = 12, sy = 7; // eye 1 square
	const int sq_x0 = int(w) / 2 - square_size / 2, sq_y0 = int(h) / 2 - square_size / 2;

	std::vector<frame_spec> frames;
	for (int i = 0; i < iterations; ++i)
		frames.push_back({dx * i, dy * i, sq_x0 + sx * i - sx * iterations / 2, sq_y0 + sy * i - sy * iterations / 2});

	for (size_t i = 0; i < frames.size(); ++i)
	{
		render(w, h, bg0, bg1, fg, frames[i], staging.data<uint8_t>());
		vmaFlushAllocation(vk_allocator::instance(), staging, 0, VK_WHOLE_SIZE);

		cmd.reset();
		cmd.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
		for (int e = 0; e < 2; ++e)
		{
			vk::ImageMemoryBarrier2 b{
			        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
			        .dstStageMask = vk::PipelineStageFlagBits2::eCopy,
			        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
			        .oldLayout = vk::ImageLayout::eUndefined,
			        .newLayout = vk::ImageLayout::eTransferDstOptimal,
			        .image = src[e].image,
			        .subresourceRange = {.aspectMask = vk::ImageAspectFlagBits::eColor, .levelCount = 1, .layerCount = 1},
			};
			cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
			cmd.copyBufferToImage(vk::Buffer(staging), vk::Image(src[e].image), vk::ImageLayout::eTransferDstOptimal,
			                      vk::BufferImageCopy{
			                              .bufferOffset = e * eye_bytes,
			                              .imageSubresource = {.aspectMask = vk::ImageAspectFlagBits::eColor, .layerCount = 1},
			                              .imageExtent = {w, h, 1},
			                      });
			b.srcStageMask = vk::PipelineStageFlagBits2::eCopy;
			b.srcAccessMask = vk::AccessFlagBits2::eTransferWrite;
			b.dstStageMask = vk::PipelineStageFlagBits2::eComputeShader;
			b.dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead;
			b.oldLayout = vk::ImageLayout::eTransferDstOptimal;
			b.newLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
			cmd.pipelineBarrier2({.imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b});
		}
		// Upload in its own submission so that the luma timestamps only measure the luma pass
		cmd.end();
		{
			vk::SemaphoreSubmitInfo up_signal{.semaphore = *sem, .value = ++sem_value, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
			vk::CommandBufferSubmitInfo up_ci{.commandBuffer = *cmd};
			std::unique_lock lock{vk.queue.mutex};
			vk.queue.queue.submit2(vk::SubmitInfo2{
			        .commandBufferInfoCount = 1,
			        .pCommandBufferInfos = &up_ci,
			        .signalSemaphoreInfoCount = 1,
			        .pSignalSemaphoreInfos = &up_signal,
			});
		}
		(void)vk.device.waitSemaphores(vk::SemaphoreWaitInfo{.semaphoreCount = 1, .pSemaphores = &*sem, .pValues = &sem_value}, UINT64_MAX);
		cmd.reset();
		cmd.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
		const bool recorded = flow.record_luma(
		        cmd,
		        i + 1,
		        {*src[0].view, *src[1].view},
		        {xrt_rect{.offset = {0, 0}, .extent = {int(w), int(h)}}, xrt_rect{.offset = {0, 0}, .extent = {int(w), int(h)}}},
		        false,
		        {flow_pose{}, flow_pose{}},
		        {flow_fov{}, flow_fov{}});
		cmd.end();
		vk::SemaphoreSubmitInfo signal{.semaphore = *sem, .value = ++sem_value, .stageMask = vk::PipelineStageFlagBits2::eAllCommands};
		vk::CommandBufferSubmitInfo ci{.commandBuffer = *cmd};
		{
			std::unique_lock lock{vk.queue.mutex};
			vk.queue.queue.submit2(vk::SubmitInfo2{
			        .commandBufferInfoCount = 1,
			        .pCommandBufferInfos = &ci,
			        .signalSemaphoreInfoCount = 1,
			        .pSignalSemaphoreInfos = &signal,
			});
		}
		if (recorded)
			flow.submit(*sem, sem_value);
		else
			std::printf("frame %zu skipped\n", i + 1);
		// like the compositor: wait for the main submission before the next frame
		(void)vk.device.waitSemaphores(vk::SemaphoreWaitInfo{.semaphoreCount = 1, .pSemaphores = &*sem, .pValues = &sem_value}, UINT64_MAX);
		// leave the flow some time (one frame at 45 Hz)
		std::this_thread::sleep_for(std::chrono::milliseconds(std::getenv("TEST_FLOW_SLEEP_MS") ? std::atoi(std::getenv("TEST_FLOW_SLEEP_MS")) : 22));
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(200));

	std::lock_guard lock(m);
	double luma_us = 0, flow_us = 0;
	int timed = 0;
	bool ok = true;
	// Static camera, constant depth: the residual is the whole content motion
	flow_depth_frame depth{
	        .valid = true,
	        .width = 64,
	        .height = 64,
	        .near_z = {0.05f, 0.05f},
	        .far_z = {100.f, 100.f},
	        .format = spacewarp_depth_format::d16_log_depth,
	        .precision_bits = 12,
	        .codes = std::vector<uint16_t>(2 * 64 * 64, 2048),
	};
	flow_residual_params params;
	params.step_px = 1;
	for (auto & [r, data]: results)
	{
		r.flow = {data.flow[0].data(), data.flow[1].data()};
		r.projection = {data.projection[0].data(), data.projection[1].data()};
		if (check and r.frame_idx >= 9)
		{
			flow_residual_input in{
			        .luma_width = r.luma_width,
			        .luma_height = r.luma_height,
			        .grid_width = r.width,
			        .grid_height = r.height,
			        .flow = r.flow,
			        .projection = r.projection,
			        .cur_pose = r.pose,
			        .prev_pose = r.prev_pose,
			        .cur_fov = r.fov,
			        .prev_fov = r.prev_fov,
			        .depth = &depth,
			};
			std::vector<int8_t> res;
			flow_residual_stats rs;
			const auto t0 = std::chrono::steady_clock::now();
			const bool computed = compute_flow_residual(in, params, res, rs);
			const double cpu_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			// Cells with a full rank projection must carry exactly the motion (MV convention: +content motion)
			auto check_region = [&](int eye, int x0, int y0, int x1, int y1, int ex, int ey, size_t & full, size_t & exact, size_t & nonzero, size_t & n) {
				for (uint32_t by = 0; by < r.height; ++by)
					for (uint32_t bx = 0; bx < r.width; ++bx)
					{
						const int px = bx * 8, py = by * 8;
						if (px < x0 or py < y0 or px + 8 > x1 or py + 8 > y1)
							continue;
						const size_t i = size_t(by) * r.width + bx;
						const int8_t * q = res.data() + (size_t(eye) * r.width * r.height + i) * 2;
						const uint32_t p = data.projection[eye][i];
						const bool full_rank = int8_t(p & 0xff) >= 120 and int8_t((p >> 16) & 0xff) >= 120;
						++n;
						nonzero += q[0] or q[1];
						if (full_rank)
						{
							++full;
							exact += q[0] == ex and q[1] == ey;
						}
					}
			};
			const int margin = 48;
			const auto & f = frames[r.frame_idx - 1];
			size_t g_full = 0, g_exact = 0, g_nz = 0, g_n = 0, s_full = 0, s_exact = 0, s_nz = 0, s_n = 0, b_full = 0, b_exact = 0, b_nz = 0, b_n = 0;
			if (computed)
			{
				check_region(0, margin + 5, margin + 3, w - margin, h - margin, dx, dy, g_full, g_exact, g_nz, g_n);
				check_region(1, f.square_x + 16, f.square_y + 16, f.square_x + square_size - 16, f.square_y + square_size - 16, sx, sy, s_full, s_exact, s_nz, s_n);
				check_region(1, margin, margin, int(w) / 4, int(h) - margin, 0, 0, b_full, b_exact, b_nz, b_n);
			}
			auto pct = [](size_t a, size_t b) { return b ? 100.0 * a / b : 0.0; };
			std::printf("  residual: eye0 nonzero %.0f%% full-rank %.0f%% exact %.0f%% | square nonzero %.0f%% full-rank %.0f%% exact %.0f%% | bg nonzero %.2f%% | total nonzero %.1f%% cpu %.1f ms\n",
			            pct(g_nz, g_n),
			            pct(g_full, g_n),
			            pct(g_exact, g_full),
			            pct(s_nz, s_n),
			            pct(s_full, s_n),
			            pct(s_exact, s_full),
			            pct(b_nz, b_n),
			            pct(rs.nonzero, rs.cells),
			            cpu_ms);
			ok = ok and computed and pct(g_exact, g_full) > 90 and pct(s_exact, s_full) > 80 and pct(b_nz, b_n) < 2;
		}
		if (r.frame_idx > 2)
		{
			luma_us += r.luma_gpu_us;
			flow_us += r.flow_gpu_us;
			++timed;
		}
		if (not check)
			continue;

		const int margin = 48;
		// eye 0: interior, expect v = (-dx, -dy)
		auto g = region_stats(r, 0, margin + std::abs(dx), margin + std::abs(dy), w - margin, h - margin, -dx, -dy);
		// eye 1: square interior and background
		const auto & f = frames[r.frame_idx - 1];
		auto sq = region_stats(r, 1, f.square_x + 16, f.square_y + 16, f.square_x + square_size - 16, f.square_y + square_size - 16, -sx, -sy);
		auto bg = region_stats(r, 1, margin, margin, int(w) / 4, int(h) - margin, 0, 0);
		std::printf("frame %2lu (prev %2lu) scd=%x/%x eye0 mean=(%.2f,%.2f) exact=%.0f%% | square mean=(%.2f,%.2f) exact=%.0f%% | bg mean=(%.2f,%.2f) exact=%.0f%% | gpu luma %.0fus flow %.0fus\n",
		            (unsigned long)r.frame_idx,
		            (unsigned long)r.prev_frame_idx,
		            r.scd_history[0],
		            r.scd_history[1],
		            g.mean_x,
		            g.mean_y,
		            100 * g.frac_exact,
		            sq.mean_x,
		            sq.mean_y,
		            100 * sq.frac_exact,
		            bg.mean_x,
		            bg.mean_y,
		            100 * bg.frac_exact,
		            r.luma_gpu_us,
		            r.flow_gpu_us);
		// FFX zeroes the flow while the scene change history is set (first frames)
		if (r.frame_idx >= 9)
			ok = ok and g.frac_exact > 0.9 and sq.frac_exact > 0.8 and bg.frac_exact > 0.95;
	}
	if (timed)
		std::printf("average gpu: luma %.0f us, flow %.0f us (%d frames)\n", luma_us / timed, flow_us / timed, timed);
	return ok;
}

} // namespace

int main(int argc, char ** argv)
{
	vk_bundle vk;
	uint32_t w = 1000, h = 1080;
	if (argc >= 3)
	{
		w = std::atoi(argv[1]);
		h = std::atoi(argv[2]);
	}
	bool ok = run(vk, w, h, true, 14);
	if (argc < 3)
		run(vk, 4128, 4324, false, 12);
	std::printf("%s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
