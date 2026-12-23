// SPDX-License-Identifier: GPL-3.0-or-later
// Upload the PoC image shifted by (+5,-3) in the left eye and (-7,+4)
// in the right. Run the live capture/worker and check all sampled PPMs.
#include "compositor/flow_capture.h"
#include "spacewarp_flow_receiver.h"
#include "utils/wivrn_vk_bundle.h"
#include "wivrn_serialization.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <thread>

using namespace wivrn;
using namespace std::chrono_literals;

namespace
{
constexpr int kShiftX[2] = {5, -7};
constexpr int kShiftY[2] = {-3, 4};

struct test_image
{
	image_allocation image;
	vk::raii::ImageView view = nullptr;
};

struct harness
{
	vk_bundle vk;
	uint32_t w = 0, h = 0, pixels = 0;
	size_t eye_bytes = 0;
	std::vector<float> rgb;
	std::array<test_image, 2> src;
	buffer_allocation staging;
	vk::raii::CommandPool pool = nullptr;
	vk::raii::CommandBuffer cmd = nullptr;
	vk::raii::Semaphore sem = nullptr;
	vk::raii::QueryPool timer = nullptr;
	float period = 0;
	uint64_t sem_value = 0;
	std::array<xrt_rect, 2> rect{};
	std::vector<uint16_t> codes;

	harness(const char * model_dir)
	{
		const auto model = flow::inspect_model(model_dir);
		w = h = model.size;
		pixels = model.pixels();
		eye_bytes = size_t(w) * h * 4;
		rgb.resize(3 * pixels);
		if (!std::ifstream(std::filesystem::path(model_dir) / "in0.bin", std::ios::binary)
		             .read(reinterpret_cast<char *>(rgb.data()), rgb.size() * sizeof(float)))
			throw std::runtime_error("expected in0.bin");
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
		staging = buffer_allocation{
		        vk.device,
		        vk::BufferCreateInfo{.size = 2 * eye_bytes, .usage = vk::BufferUsageFlagBits::eTransferSrc},
		        VmaAllocationCreateInfo{
		                .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
		                .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
		        },
		        "test staging",
		};
		pool = vk::raii::CommandPool(vk.device, vk::CommandPoolCreateInfo{
		                                                .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
		                                                .queueFamilyIndex = vk.queue.family_index,
		                                        });
		cmd = std::move(vk.device.allocateCommandBuffers({.commandPool = *pool, .level = vk::CommandBufferLevel::ePrimary, .commandBufferCount = 1})[0]);
		sem = vk::raii::Semaphore(vk.device, vk::StructureChain{vk::SemaphoreCreateInfo{}, vk::SemaphoreTypeCreateInfo{.semaphoreType = vk::SemaphoreType::eTimeline}}.get());
		timer = vk::raii::QueryPool(vk.device, vk::QueryPoolCreateInfo{.queryType = vk::QueryType::eTimestamp, .queryCount = 2});
		period = vk.physical_device.getProperties().limits.timestampPeriod;
		rect.fill(xrt_rect{.extent = {int(w), int(h)}});
		codes.assign(420 * 440 * 2, 2048);
	}

	flow::frame make_frame(uint64_t id) const
	{
		flow::frame info;
		info.id = id;
		info.app_display_time_ns = static_cast<int64_t>(id) * 22'222'000LL;
		info.predicted_display_time_ns = info.app_display_time_ns + 11'111'000LL;
		for (int e = 0; e < 2; ++e)
		{
			info.pose[e].orientation.w = 1;
			info.fov[e] = {-0.8f, 0.8f, 0.8f, -0.8f};
		}
		return info;
	}

	bool submit_frame(flow::capture & cap, depth_sink_fn & sink, uint64_t id, bool enabled, bool send_depth = true, std::optional<uint64_t> prev_ref = std::nullopt, uint8_t flags = 0, float refresh_hz = 90.f)
	{
		auto * dst = staging.data<uint8_t>();
		for (int e = 0; e < 2; ++e)
			for (int y = 0; y < int(h); ++y)
				for (int x = 0; x < int(w); ++x)
				{
					int px = (x - int(id % 2) * kShiftX[e] + int(w)) % int(w);
					int py = (y - int(id % 2) * kShiftY[e] + int(h)) % int(h);
					auto * pixel = dst + e * eye_bytes + 4 * ((h - 1 - y) * w + x);
					for (int c = 0; c < 3; ++c)
						pixel[c] = uint8_t(rgb[c * pixels + py * w + px]);
					pixel[3] = 255;
				}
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
			cmd.copyBufferToImage(vk::Buffer(staging), vk::Image(src[e].image), vk::ImageLayout::eTransferDstOptimal, vk::BufferImageCopy{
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

		cmd.resetQueryPool(*timer, 0, 2);
		cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *timer, 0);
		const bool recorded = cap.record(cmd, make_frame(id), {*src[0].view, *src[1].view}, rect, true, enabled ? refresh_hz / 2 : refresh_hz, enabled ? 2u : 1u);
		cmd.writeTimestamp(vk::PipelineStageFlagBits::eBottomOfPipe, *timer, 1);
		cmd.end();
		vk::SemaphoreSubmitInfo signal{.semaphore = *sem, .value = ++sem_value, .stageMask = vk::PipelineStageFlagBits2::eComputeShader};
		vk::CommandBufferSubmitInfo ci{.commandBuffer = *cmd};
		vk.queue.queue.submit2(vk::SubmitInfo2{.commandBufferInfoCount = 1, .pCommandBufferInfos = &ci, .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &signal});
		(void)vk.device.waitSemaphores(vk::SemaphoreWaitInfo{.semaphoreCount = 1, .pSemaphores = &*sem, .pValues = &sem_value}, UINT64_MAX);
		auto [res, ts] = timer.getResults<uint64_t>(0, 2, 16, 8, vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);
		if (recorded && send_depth)
		{
			cap.complete(float(ts[1] - ts[0]) * period / 1000.f);
			std::optional<to_headset::spacewarp_data_shard::app_delta_t> delta;
			if (prev_ref)
				delta = to_headset::spacewarp_data_shard::app_delta_t{*prev_ref, {{0, 0, 0, 1}, {0, 0, 0}}};
			sink(encoded_depth_frame{.frame_idx = id, .width = 420, .height = 440, .flags = flags, .app_delta = delta, .codes = codes});
		}
		return recorded;
	}

	void wait_ready(flow::capture & cap, depth_sink_fn & sink)
	{
		for (int attempt = 0; attempt < 500; ++attempt)
		{
			if (submit_frame(cap, sink, 1, true, false))
			{
				cap.complete(0.f);
				cap.reset();
				return;
			}
			std::this_thread::sleep_for(20ms);
		}
		throw std::runtime_error("flow capture did not become ready");
	}
};

struct ppm_file
{
	int width = 0, height = 0;
	std::vector<uint8_t> data;
};

ppm_file read_ppm(const std::filesystem::path & path)
{
	std::ifstream ppm(path, std::ios::binary);
	std::string magic;
	int width = 0, height = 0, maxval = 0;
	if (!(ppm >> magic >> width >> height >> maxval) || magic != "P6" || maxval != 255)
		throw std::runtime_error("bad PPM header: " + path.string());
	ppm.get();
	ppm_file out{width, height, std::vector<uint8_t>(static_cast<size_t>(width) * height * 3)};
	if (!ppm.read(reinterpret_cast<char *>(out.data.data()), out.data.size()))
		throw std::runtime_error("short PPM: " + path.string());
	return out;
}

void verify_dump_dir(const std::filesystem::path & dir, uint32_t w, uint32_t h, uint64_t & out_checked, uint64_t min_id = 0, uint64_t * out_post_min_count = nullptr)
{
	out_checked = 0;
	if (out_post_min_count)
		*out_post_min_count = 0;
	for (const auto & entry: std::filesystem::directory_iterator(dir))
	{
		if (entry.path().extension() != ".ppm")
			continue;
		const std::string name = entry.path().filename().string();
		unsigned long prev = 0, id = 0;
		if (std::sscanf(name.c_str(), "flow-%lu-%lu.ppm", &prev, &id) != 2 || prev + 1 != id)
			throw std::runtime_error("bad frame pair: " + name);
		auto meta_path = entry.path();
		meta_path.replace_extension(".txt");
		if (!std::filesystem::exists(meta_path) || std::filesystem::file_size(meta_path) == 0)
			throw std::runtime_error("missing or empty companion metadata: " + meta_path.string());
		const auto img = read_ppm(entry.path());
		if (img.width != 6 * int(w) || img.height != 2 * int(h))
			throw std::runtime_error("bad output shape");
		for (int e = 0; e < 2; ++e)
		{
			int good = 0, retained = 0;
			for (int y = 32; y < int(h) - 32; ++y)
				for (int x = 32; x < int(w) - 32; ++x)
				{
					const auto * v = img.data.data() + 3 * ((e * h + y) * img.width + 3 * w + x);
					const auto * filtered = v + 6 * w;
					if (filtered[0] != 128 || filtered[1] != 128 || filtered[2] != 128)
					{
						if (!std::equal(v, v + 3, filtered))
							throw std::runtime_error("filter changed motion vector");
						++retained;
					}
					const int sign = (id % 2) ? 1 : -1;
					good += std::abs(int(v[0]) - 128 - 8 * kShiftX[e] * sign) <= 4 && std::abs(int(v[1]) - 128 - 8 * kShiftY[e] * sign) <= 4;
				}
			const float rate = float(good) / ((w - 64) * (h - 64));
			std::printf("frame %lu, eye %d, within 0.5 px: %.2f%%\n", id, e, rate * 100);
			if (rate < 0.95f)
				throw std::runtime_error("wrong residual");
			if (!retained)
				throw std::runtime_error("filter suppressed all motion");
		}
		if (out_post_min_count && id >= min_id)
			++(*out_post_min_count);
		++out_checked;
	}
	if (!out_checked)
		throw std::runtime_error("no flow dumps");
}

void print_summary(const char * label, const flow::capture::summary_stats & s)
{
	const auto & c = s.counts;
	const double over_pct = c.analyzed ? 100.0 * c.over_budget / c.analyzed : 0.0;
	std::printf("[%s] mode=%s elapsed=%.2fs pairs=%lu analyzed=%lu over_frame=%lu(%.2f%%) drop=%lu(%lu/%lu/%lu) history_skip=%lu no_depth=%lu rejected=%lu\n",
	            label, s.pipelined ? "parallel" : "serial", s.elapsed_s,
	            s.pairs, c.analyzed, c.over_budget, over_pct,
	            c.dropped, c.dropped_slot, c.dropped_infer, c.dropped_post,
	            c.history_skip, c.no_depth, c.rejected);
	std::printf("[%s] ms(p50/p95/p99): publish=%.2f/%.2f/%.2f queue=%.2f/%.2f/%.2f copy=%.2f/%.2f/%.2f stereo=%.2f/%.2f/%.2f post_q=%.2f/%.2f/%.2f depth_wait=%.2f/%.2f/%.2f post=%.2f/%.2f/%.2f total=%.2f/%.2f/%.2f\n",
	            label,
	            s.publish.p50, s.publish.p95, s.publish.p99,
	            s.queue.p50, s.queue.p95, s.queue.p99,
	            s.copy.p50, s.copy.p95, s.copy.p99,
	            s.stereo.p50, s.stereo.p95, s.stereo.p99,
	            s.post_queue.p50, s.post_queue.p95, s.post_queue.p99,
	            s.depth_wait.p50, s.depth_wait.p95, s.depth_wait.p99,
	            s.post.p50, s.post.p95, s.post.p99,
	            s.total.p50, s.total.p95, s.total.p99);
}

void check_counters(const flow::capture::counters & stats, bool expect_drop = false, bool allow_reject = false)
{
	if (stats.dropped != stats.dropped_slot + stats.dropped_infer + stats.dropped_post)
		throw std::runtime_error("dropped counter sum mismatch");
	if (stats.no_depth)
		throw std::runtime_error("unexpected no_depth");
	if (!allow_reject && stats.rejected)
		throw std::runtime_error("unexpected rejected");
	if (!allow_reject && stats.history_skip)
		throw std::runtime_error("unexpected history_skip");
	if (expect_drop && !stats.dropped)
		throw std::runtime_error("expected dropped frames under stress");
}

std::string make_temp_dir(const char * prefix)
{
	std::string tmpl = std::string("/tmp/") + prefix + "-XXXXXX";
	if (!mkdtemp(tmpl.data()))
		throw std::runtime_error("mkdtemp failed");
	return tmpl;
}

size_t verify_csv(const std::filesystem::path & csv_path)
{
	std::ifstream in(csv_path);
	if (!in)
		throw std::runtime_error("missing CSV file: " + csv_path.string());
	std::string header;
	if (!std::getline(in, header) || !header.starts_with("t_s,epoch,mode,frame_id,prev_id,depth_ref,status,"))
		throw std::runtime_error("bad CSV header: " + header);
	size_t analyzed_rows = 0;
	for (std::string line; std::getline(in, line);)
	{
		if (line.empty())
			continue;
		if (line.find(",analyzed,") != std::string::npos)
			++analyzed_rows;
	}
	if (analyzed_rows < 100)
		throw std::runtime_error("too few analyzed CSV rows: " + std::to_string(analyzed_rows));
	return analyzed_rows;
}

void run_compare(harness & h, const char * model_dir)
{
	const auto dir_serial = std::filesystem::path(make_temp_dir("wivrn-flow-cmp-s"));
	const auto dir_parallel = std::filesystem::path(make_temp_dir("wivrn-flow-cmp-p"));
	const auto csv_serial = dir_serial / "stats.csv";
	const auto csv_parallel = dir_parallel / "stats.csv";

	auto run_one = [&](bool pipelined, const std::filesystem::path & dump_dir, const std::filesystem::path & csv_path) {
		setenv("WIVRN_FLOW_PIPELINE", pipelined ? "1" : "0", 1);
		setenv("WIVRN_FLOW_DUMP_DIR", dump_dir.c_str(), 1);
		setenv("WIVRN_FLOW_STATS_CSV", csv_path.c_str(), 1);
		unsetenv("WIVRN_FLOW_DUMP_SKIP");
		flow::capture::summary_stats sum;
		{
			flow::capture cap(h.vk, model_dir);
			auto sink = cap.observe({});
			h.wait_ready(cap, sink);
			const auto start = std::chrono::steady_clock::now();
			for (uint64_t i = 0; i < 120; ++i)
			{
				const uint64_t id = 101 + i;
				h.submit_frame(cap, sink, id, true, true, id - 1);
				std::this_thread::sleep_until(start + 30ms * (i + 1));
			}
			h.vk.device.waitIdle();
			std::this_thread::sleep_for(200ms);
			sum = cap.summary();
		}
		print_summary(pipelined ? "compare-parallel" : "compare-serial", sum);
		check_counters(sum.counts);
		if (sum.pipelined != pipelined)
			throw std::runtime_error("summary pipelined flag mismatch");
		if (!pipelined && sum.post_queue.p99 != 0.f)
			throw std::runtime_error("serial mode post_queue.p99 must be 0");
		const size_t csv_rows = verify_csv(csv_path);
		std::printf("[%s] csv analyzed rows=%zu\n", pipelined ? "compare-parallel" : "compare-serial", csv_rows);
		return sum;
	};

	run_one(false, dir_serial, csv_serial);
	run_one(true, dir_parallel, csv_parallel);

	auto collect_ppms = [](const std::filesystem::path & d) {
		std::map<std::string, std::filesystem::path> out;
		for (const auto & e: std::filesystem::directory_iterator(d))
			if (e.path().extension() == ".ppm")
				out.emplace(e.path().filename().string(), e.path());
		return out;
	};
	const auto ppms_s = collect_ppms(dir_serial);
	const auto ppms_p = collect_ppms(dir_parallel);
	if (ppms_s.empty() || ppms_s.size() != ppms_p.size())
		throw std::runtime_error("compare PPM count mismatch");
	uint64_t total_diff_bytes = 0;
	int max_diff = 0;
	size_t total_bytes = 0;
	for (const auto & [name, path_s]: ppms_s)
	{
		auto it = ppms_p.find(name);
		if (it == ppms_p.end())
			throw std::runtime_error("missing parallel PPM: " + name);
		const auto a = read_ppm(path_s);
		const auto b = read_ppm(it->second);
		if (a.width != b.width || a.height != b.height || a.data.size() != b.data.size())
			throw std::runtime_error("PPM shape mismatch: " + name);
		for (size_t i = 0; i < a.data.size(); ++i)
		{
			const int d = std::abs(int(a.data[i]) - int(b.data[i]));
			if (d > 0)
			{
				++total_diff_bytes;
				max_diff = std::max(max_diff, d);
			}
		}
		total_bytes += a.data.size();
	}
	const double diff_pct = total_bytes ? 100.0 * total_diff_bytes / total_bytes : 0.0;
	std::printf("[compare] ppms=%zu diff_bytes=%lu/%zu (%.5f%%) max_diff=%d\n",
	            ppms_s.size(), total_diff_bytes, total_bytes, diff_pct, max_diff);
	if (max_diff > 1 || diff_pct >= 0.01)
		throw std::runtime_error("serial vs parallel PPM divergence exceeds tolerance");
	std::filesystem::remove_all(dir_serial);
	std::filesystem::remove_all(dir_parallel);
	std::puts("PASS compare serial vs parallel");
}

void run_reset(harness & h, const char * model_dir)
{
	const auto dir = std::filesystem::path(make_temp_dir("wivrn-flow-reset"));
	setenv("WIVRN_FLOW_PIPELINE", "1", 1);
	setenv("WIVRN_FLOW_DUMP_DIR", dir.c_str(), 1);
	unsetenv("WIVRN_FLOW_DUMP_SKIP");
	unsetenv("WIVRN_FLOW_STATS_CSV");

	flow::capture::summary_stats sum;
	{
		flow::capture cap(h.vk, model_dir);
		auto sink = cap.observe({});
		h.wait_ready(cap, sink);
		auto start = std::chrono::steady_clock::now();
		for (uint64_t i = 1; i <= 60; ++i)
		{
			h.submit_frame(cap, sink, i, true, true, i - 1);
			std::this_thread::sleep_until(start + 22222us * i);
		}
		// Reset while inference and post-processing are actively running.
		cap.reset();
		start = std::chrono::steady_clock::now();
		for (uint64_t i = 0; i < 120; ++i)
		{
			const uint64_t id = 1001 + i;
			const uint8_t flags = i == 0 ? spacewarp_flag_discontinuity : 0;
			const std::optional<uint64_t> prev = i == 0 ? std::nullopt : std::optional<uint64_t>(id - 1);
			h.submit_frame(cap, sink, id, true, true, prev, flags);
			std::this_thread::sleep_until(start + 22222us * (i + 1));
		}
		h.vk.device.waitIdle();
		std::this_thread::sleep_for(200ms);
		sum = cap.summary();
	}
	print_summary("reset", sum);
	check_counters(sum.counts, false, true);
	uint64_t checked = 0, post_reset_dumps = 0;
	verify_dump_dir(dir, h.w, h.h, checked, 1002, &post_reset_dumps);
	std::printf("[reset] checked=%lu post_reset_dumps=%lu\n", checked, post_reset_dumps);
	if (!post_reset_dumps)
		throw std::runtime_error("no post-reset dumps produced");
	std::filesystem::remove_all(dir);
	std::puts("PASS pipelined reset");
}

void verify_motion(const decoded_flow_frame & f, uint32_t source_width)
{
	const float ndc_to_px = 0.5f * source_width;
	const int sign = (f.frame_idx % 2) ? 1 : -1;
	for (int e = 0; e < 2; ++e)
	{
		int good = 0, nonzero = 0;
		const int margin = 16;
		for (int y = margin; y < int(f.height) - margin; ++y)
			for (int x = margin; x < int(f.width) - margin; ++x)
			{
				const size_t idx = (size_t(e) * f.height * f.width + y * f.width + x) * 2;
				const int8_t qx = f.data[idx], qy = f.data[idx + 1];
				if (qx == 0 && qy == 0)
					continue;
				++nonzero;
				const float vx = float(qx) * f.ndc_step[0] * ndc_to_px;
				const float vy = float(qy) * f.ndc_step[1] * ndc_to_px;
				// Note: total_ndc = -2*backward_px/S => positive shift (+5,-3) produces (+5,-3) in source px after scaling.
				if (std::abs(vx - float(kShiftX[e] * sign)) <= 0.5f &&
				    std::abs(vy - float(kShiftY[e] * sign)) <= 0.5f)
					++good;
			}
		const float rate = nonzero ? float(good) / float(nonzero) : 0.f;
		std::printf("[send] frame %lu eye %d nonzero=%d within 0.5 px: %.2f%%\n",
		            f.frame_idx, e, nonzero, rate * 100.f);
		if (nonzero < 100 || rate < 0.95f)
			throw std::runtime_error("decoded flow vectors do not match expected shift");
	}
}

void run_refresh(harness & h, const char * model_dir)
{
	if (h.w <= 256)
		throw std::runtime_error("--refresh requires a larger base model");
	unsetenv("WIVRN_FLOW_DUMP_DIR");
	setenv("WIVRN_FLOW_SEND", "1", 1);
	setenv("WIVRN_FLOW_GRID_DIV", "1", 1);
	setenv("WIVRN_FLOW_FILTER", "0", 1);
	setenv("WIVRN_FLOW_STEP_PX", "0.25", 1);
	setenv("WIVRN_FLOW_MAX_KB", "160", 1);
	setenv("WIVRN_FLOW_MAX_AGE_MS", "200", 1);
	spacewarp_flow_receiver rx(spacewarp_flow_receiver::threading::inline_decode);
	std::atomic<uint64_t> latest{0};
	std::atomic<bool> bad_pair{false};
	constexpr uint64_t frames = 8;
	constexpr std::array rates{72, 90, 120, 144, 90, 120, 72};
	auto size_for = [&](uint64_t id) { return rates.at((id - 100) / frames) >= 120 ? 256u : h.w; };
	flow::capture cap(h.vk, model_dir);
	auto sink = cap.observe({});
	cap.set_sink([&](const encoded_flow_frame & f) {
		const auto size = size_for(f.frame_idx);
		const auto & hdr = f.header;
		if (size_for(hdr.prev_frame_idx) != size || hdr.width != size || hdr.height != size ||
		    hdr.luma_width != size || hdr.luma_height != size || hdr.prev_frame_idx + 1 != f.frame_idx)
			bad_pair = true;
		spacewarp_emit_flow_shards(f, to_headset::spacewarp_flow_shard::max_payload_size,
		        [&](to_headset::spacewarp_flow_shard && s) { rx.push_shard(std::move(s)); });
		latest = f.frame_idx;
	});
	h.wait_ready(cap, sink);
	for (size_t i = 0; i < rates.size(); ++i)
	{
		for (uint64_t n = 0; n < frames; ++n)
		{
			const uint64_t id = 100 + frames * i + n;
			h.submit_frame(cap, sink, id, true, true, id - 1, 0, rates[i]);
			// Exercise the rate selection independently of GPU throughput.
			std::this_thread::sleep_for(70ms);
		}
		auto f = rx.lookup(latest.load());
		if (!f || (f->frame_idx - 100) / frames != i || bad_pair || rx.get_stats().frames_failed)
			throw std::runtime_error("missing or mismatched flow after refresh switch");
		std::printf("[refresh] %d Hz -> %ux%u\n", rates[i], f->width, f->height);
		verify_motion(*f, h.w);
	}
	std::puts("PASS refresh switching");
}

void run_send(harness & h, const char * model_dir)
{
	unsetenv("WIVRN_FLOW_DUMP_DIR");
	unsetenv("WIVRN_FLOW_STATS_CSV");
	setenv("WIVRN_FLOW_PIPELINE", "1", 1);

	// 1) WIVRN_FLOW_SEND=0 (off): zero packets emitted even with sink registered
	setenv("WIVRN_FLOW_SEND", "0", 1);
	std::atomic<uint64_t> off_count{0};
	{
		flow::capture cap(h.vk, model_dir);
		auto sink = cap.observe({});
		cap.set_sink([&](const encoded_flow_frame &) { ++off_count; });
		h.wait_ready(cap, sink);
		const auto start = std::chrono::steady_clock::now();
		for (uint64_t i = 0; i < 40; ++i)
		{
			const uint64_t id = 10 + i;
			h.submit_frame(cap, sink, id, true, true, id - 1);
			std::this_thread::sleep_until(start + 22222us * (i + 1));
		}
		h.vk.device.waitIdle();
		std::this_thread::sleep_for(150ms);
		cap.set_sink({});
		if (off_count.load() != 0 || cap.tx_statistics().sent != 0)
			throw std::runtime_error("flow packets emitted while WIVRN_FLOW_SEND=0");
	}
	std::puts("[send] WIVRN_FLOW_SEND=0 emitted 0 packets");

	// 2) WIVRN_FLOW_SEND=1: pipe emitted frames through spacewarp_emit_flow_shards -> spacewarp_flow_receiver
	setenv("WIVRN_FLOW_SEND", "1", 1);
	setenv("WIVRN_FLOW_GRID_DIV", "2", 1);
	setenv("WIVRN_FLOW_STEP_PX", "0.25", 1);
	setenv("WIVRN_FLOW_MAX_KB", "160", 1);
	setenv("WIVRN_FLOW_MAX_AGE_MS", "200", 1);
	spacewarp_flow_receiver rx(spacewarp_flow_receiver::threading::inline_decode);
	std::atomic<uint64_t> emitted{0};
	std::vector<uint64_t> decoded_ids;
	std::mutex ids_mtx;
	flow::sender::stats tx{};
	const auto t_begin = std::chrono::steady_clock::now();
	{
		flow::capture cap(h.vk, model_dir);
		auto sink = cap.observe({});
		cap.set_sink([&](const encoded_flow_frame & f) {
			++emitted;
			std::vector<uint8_t> payload_copy(f.compressed_payload.begin(), f.compressed_payload.end());
			encoded_flow_frame ef = f;
			ef.compressed_payload = payload_copy;
			const size_t n = spacewarp_emit_flow_shards(ef, to_headset::spacewarp_flow_shard::max_payload_size, [&](to_headset::spacewarp_flow_shard && s) {
				std::vector<uint8_t> owned(s.payload.begin(), s.payload.end());
				s.payload = owned;
				serialization_packet p;
				p.serialize(s);
				std::vector<uint8_t> wire;
				for (const auto & sp: static_cast<std::vector<std::span<uint8_t>> &>(p))
					wire.insert(wire.end(), sp.begin(), sp.end());
				std::shared_ptr<uint8_t[]> memory(new uint8_t[wire.size()]);
				std::memcpy(memory.get(), wire.data(), wire.size());
				deserialization_packet dp(memory, std::span<uint8_t>(memory.get(), wire.size()));
				rx.push_shard(dp.deserialize<to_headset::spacewarp_flow_shard>());
			});
			if (!n)
				throw std::runtime_error("spacewarp_emit_flow_shards returned 0");
			std::lock_guard lock(ids_mtx);
			decoded_ids.push_back(f.frame_idx);
		});
		h.wait_ready(cap, sink);
		const auto start = std::chrono::steady_clock::now();
		for (uint64_t i = 0; i < 60; ++i)
		{
			const uint64_t id = 100 + i;
			h.submit_frame(cap, sink, id, true, true, id - 1);
			std::this_thread::sleep_until(start + 22222us * (i + 1));
		}
		h.vk.device.waitIdle();
		std::this_thread::sleep_for(200ms);
		cap.set_sink({});
		tx = cap.tx_statistics();
	}
	const double elapsed_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t_begin).count();
	const auto rx_st = rx.get_stats();
	std::printf("[send] sent=%lu emitted=%lu empty=%lu timeout=%lu over_budget=%lu coarser=%lu avg_B=%.0f max_B=%zu rx_decoded=%lu rx_failed=%lu est_mbps=%.2f\n",
	            tx.sent, emitted.load(), tx.empty, tx.timed_out, tx.over_budget, tx.coarser,
	            tx.sent ? double(tx.total_bytes) / tx.sent : 0.0, tx.max_bytes,
	            rx_st.frames_decoded, rx_st.frames_failed,
	            elapsed_s > 0 ? double(tx.total_bytes) * 8.0 / elapsed_s / 1e6 : 0.0);
	if (tx.sent < 10 || tx.sent != emitted.load() || rx_st.frames_failed != 0 || rx_st.frames_decoded != tx.sent)
		throw std::runtime_error("unexpected send/receive counts in --send");

	// Verify decoded vectors on the latest decoded frame match (+5,-3) / (-7,+4) shifts in both eyes.
	const uint64_t check_id = decoded_ids.back();
	auto f = rx.lookup(check_id);
	if (!f || f->prev_frame_idx + 1 != f->frame_idx || f->width != h.w / 2 || f->height != h.h / 2)
		throw std::runtime_error("bad decoded flow frame metadata");
	verify_motion(*f, h.w);
	std::puts("PASS send end-to-end");
}
} // namespace

int main(int argc, char ** argv)
try
{
	const std::string_view mode = argc == 3 ? std::string_view(argv[2]) : "";
	const bool stress = mode == "--stress";
	const bool timing = mode == "--timing";
	const bool compare = mode == "--compare";
	const bool reset = mode == "--reset";
	const bool send_mode = mode == "--send";
	const bool refresh = mode == "--refresh";
	if (argc != 2 && !stress && !timing && !compare && !reset && !send_mode && !refresh)
		throw std::runtime_error("usage: test-flow-capture MODEL_DIR [--timing|--stress|--compare|--reset|--send|--refresh]");

	setenv("XRT_LOG", "info", 0);
	harness h(argv[1]);
	if (compare)
	{
		run_compare(h, argv[1]);
		return 0;
	}
	if (reset)
	{
		run_reset(h, argv[1]);
		return 0;
	}
	if (refresh)
	{
		run_refresh(h, argv[1]);
		return 0;
	}
	if (send_mode)
	{
		run_send(h, argv[1]);
		return 0;
	}

	std::string dump_path;
	if (timing || stress)
		unsetenv("WIVRN_FLOW_DUMP_DIR");
	else
	{
		dump_path = make_temp_dir("wivrn-flow");
		setenv("WIVRN_FLOW_DUMP_DIR", dump_path.c_str(), 1);
		std::printf("test output %s\n", dump_path.c_str());
	}

	flow::capture::summary_stats sum;
	{
		flow::capture cap(h.vk, argv[1]);
		auto sink = cap.observe({});
		const auto start = std::chrono::steady_clock::now();
		for (uint64_t i = 1; i <= (stress ? 675u : 225u); ++i)
		{
			const bool recorded = h.submit_frame(cap, sink, i, i > 1, true, i - 1);
			if (i == 1 && recorded)
				throw std::runtime_error("capture ran while disabled");
			std::this_thread::sleep_until(start + (stress ? 7407us : 22222us) * i);
		}
		h.vk.device.waitIdle();
		std::this_thread::sleep_for(100ms);
		sum = cap.summary();
	}
	print_summary(stress ? "stress" : timing ? "timing" : "dump", sum);
	if (sum.counts.analyzed < 20)
		throw std::runtime_error("invalid or insufficient RGB pairs");
	check_counters(sum.counts, stress, false);
	if (timing || stress)
		return 0;
	uint64_t checked = 0;
	verify_dump_dir(dump_path, h.w, h.h, checked);
	std::puts("PASS stereo capture");
	return 0;
}
catch (const std::exception & e)
{
	std::fprintf(stderr, "%s\n", e.what());
	return 1;
}
