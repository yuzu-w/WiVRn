// SPDX-License-Identifier: GPL-3.0-or-later
#include "flow_capture.h"
#include "flow_history.h"
#include "util/u_logging.h"
#include "utils/wivrn_vk_bundle.h"

#include <Eigen/Geometry>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <format>
#include <fstream>
#include <functional>
#include <numbers>
#include <semaphore>
#include <string_view>
#include <utility>

namespace wivrn::flow
{
namespace
{
using clock_type = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr int high_refresh_size = 256;
constexpr size_t kMaxSessionSamples = 200'000;

float milliseconds(clock_type::duration delta)
{
	return std::chrono::duration<float, std::milli>(delta).count();
}

capture::percentiles compute_percentiles(std::vector<float> values)
{
	if (values.empty())
		return {};
	std::ranges::sort(values);
	auto pick = [&](size_t p) {
		const size_t idx = std::min(values.size() - 1, ((values.size() * p + 99) / 100) - 1);
		return values[idx];
	};
	return {pick(50), pick(95), pick(99)};
}

std::string format_p50_p95(const capture::percentiles & p, bool has_data)
{
	return has_data ? std::format("{:.2f}/{:.2f}", p.p50, p.p95) : "-";
}

std::string format_p50_p95_p99(const capture::percentiles & p, bool has_data)
{
	return has_data ? std::format("{:.2f}/{:.2f}/{:.2f}", p.p50, p.p95, p.p99) : "-";
}

struct constants
{
	int32_t rect[2][4];
};

struct slot
{
	buffer_allocation buffer;
	vk::DescriptorSet set{};
	clock_type::time_point published;
	frame info;
	clock_type::time_point start;
	float capture_us = 0;
	float interval_ms = 0;
};

struct depth_cache
{
	enum class take_status
	{
		ok,
		timeout,
		stale_or_stopped
	};

	std::atomic<bool> active{false};
	std::mutex mutex;
	std::condition_variable_any ready;
	std::deque<depth> frames;

	void notify_all()
	{
		ready.notify_all();
	}

	void push(const encoded_depth_frame & f)
	{
		if (!active.load())
			return;
		depth d{.id = f.frame_idx, .width = f.width, .height = f.height, .near_z = f.near_z, .far_z = f.far_z, .precision = f.precision_bits, .format = f.depth_format, .flags = f.flags};
		if (f.app_delta)
		{
			d.reference = f.app_delta->prev_frame_idx;
			d.delta = f.app_delta->pose;
		}
		d.codes.assign(f.codes.begin(), f.codes.end());
		{
			std::lock_guard lock(mutex);
			if (frames.size() == 8)
				frames.pop_front();
			frames.push_back(std::move(d));
		}
		ready.notify_all();
	}

	std::pair<take_status, std::optional<depth>> take(uint64_t id, uint64_t expected_epoch, const std::atomic<uint64_t> & current_epoch, std::stop_token stop)
	{
		std::unique_lock lock(mutex);
		auto find = [&] { return std::ranges::find(frames, id, &depth::id); };
		auto pred = [&] {
			return current_epoch.load() != expected_epoch || find() != frames.end();
		};
		if (!ready.wait_for(lock, stop, 2ms, pred))
		{
			if (stop.stop_requested() || current_epoch.load() != expected_epoch)
				return {take_status::stale_or_stopped, std::nullopt};
			return {take_status::timeout, std::nullopt};
		}
		if (current_epoch.load() != expected_epoch)
			return {take_status::stale_or_stopped, std::nullopt};
		auto it = find();
		if (it == frames.end())
			return {take_status::stale_or_stopped, std::nullopt};
		depth result = std::move(*it);
		frames.erase(it);
		return {take_status::ok, std::move(result)};
	}
};

// The only caller is the active post-processing thread. Join both jobs before
// any of their spans can be reused, including the exception path.
class stereo_worker
{
	std::binary_semaphore start{0}, done{0};
	std::function<void()> job;
	std::exception_ptr failure;
	std::jthread thread{[this](std::stop_token stop) {
		pthread_setname_np(pthread_self(), "flow_post");
		while (true)
		{
			start.acquire();
			if (stop.stop_requested())
				break;
			try
			{
				job();
			}
			catch (...)
			{
				failure = std::current_exception();
			}
			done.release();
		}
	}};

public:
	~stereo_worker()
	{
		thread.request_stop();
		start.release();
	}
	template <class F>
	void run(F process)
	{
		job = [&] { process(0); };
		start.release();
		try
		{
			process(1);
		}
		catch (...)
		{
			done.acquire();
			throw;
		}
		done.acquire();
		job = {};
		if (failure)
			std::rethrow_exception(failure);
	}
};

struct timings
{
	std::vector<float> values;
	size_t limit = 0;

	void push(float v)
	{
		if (limit == 0 || values.size() < limit)
			values.push_back(v);
	}
	bool empty() const
	{
		return values.empty();
	}
	capture::percentiles percentiles() const
	{
		return compute_percentiles(values);
	}
	std::string report_p50_p95()
	{
		const bool has_data = !values.empty();
		const auto p = compute_percentiles(std::move(values));
		values.clear();
		return format_p50_p95(p, has_data);
	}
	std::string report_p50_p95_p99()
	{
		const bool has_data = !values.empty();
		const auto p = compute_percentiles(std::move(values));
		values.clear();
		return format_p50_p95_p99(p, has_data);
	}
};

struct post_job
{
	frame cur{};
	frame prev{};
	clock_type::time_point captured{};
	clock_type::time_point enqueued{};
	float capture_ms = 0;
	float interval_ms = 0;
	float publish_ms = 0;
	float queue_ms = 0;
	float copy_ms = 0;
	float stereo_ms = 0;
	std::vector<float> rgb;
	std::vector<float> old;
	std::vector<float> left;
	std::vector<float> right;
};

struct discarded_job
{
	frame cur{};
	frame prev{};
	float capture_ms = 0;
	float interval_ms = 0;
	float publish_ms = 0;
	float queue_ms = 0;
	float copy_ms = 0;
	float stereo_ms = 0;
};

discarded_job snapshot_job(const post_job & j)
{
	return {j.cur, j.prev, j.capture_ms, j.interval_ms, j.publish_ms, j.queue_ms, j.copy_ms, j.stereo_ms};
}

struct stage_metrics
{
	const char * status = "";
	frame cur{};
	frame prev{};
	int64_t depth_ref = -1;
	float capture_ms = 0;
	float interval_ms = 0;
	float publish_ms = 0;
	float queue_ms = 0;
	float copy_ms = 0;
	bool has_stereo = false;
	float stereo_ms = 0;
	bool has_post_queue = false;
	float post_queue_ms = 0;
	bool has_depth_wait = false;
	float depth_wait_ms = 0;
	bool analyzed = false;
	float wakeup_ms = 0;
	float project_ms = 0;
	float filter_ms = 0;
	float post_ms = 0;
	float total_ms = 0;
	uint64_t valid = 0;
	uint64_t moving = 0;
	uint64_t flat = 0;
	uint64_t mismatch = 0;
	uint64_t uncertain = 0;
};

Eigen::Isometry3d pose_isometry(const XrPosef & pose)
{
	const auto & q = pose.orientation;
	const auto & t = pose.position;
	return Eigen::Translation3d(t.x, t.y, t.z) * Eigen::Quaterniond(q.w, q.x, q.y, q.z).normalized();
}

void format_pose(std::ostream & os, const char * label, const XrPosef & p)
{
	os << std::format("{} pos=({:.6f}, {:.6f}, {:.6f}) quat=({:.6f}, {:.6f}, {:.6f}, {:.6f})\n",
	                  label, p.position.x, p.position.y, p.position.z,
	                  p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w);
}

void format_fov(std::ostream & os, const char * label, const XrFovf & f)
{
	os << std::format("{} l={:.6f} r={:.6f} u={:.6f} d={:.6f}\n",
	                  label, f.angleLeft, f.angleRight, f.angleUp, f.angleDown);
}

struct rel_motion
{
	double rot_deg = 0;
	double trans_m = 0;
};

rel_motion compute_rel_motion(const Eigen::Isometry3d & m)
{
	const Eigen::AngleAxisd aa(m.rotation());
	return {std::abs(aa.angle()) * (180.0 / std::numbers::pi), m.translation().norm()};
}

// Two rows (L/R): RGB, total, static, raw residual, uncertainty, filtered residual.
// Red and green encode signed X/Y around neutral grey. Magenta = rejected.
void dump(const std::filesystem::path & dir, const frame & cur, const frame & prev, const depth & d, const float * rgb, const std::vector<sample> & data, int size, bool pipelined, float interval_ms)
{
	const int pixels = size * size;
	std::vector<uint8_t> image(2 * pixels * 6 * 3);
	for (int e = 0; e < 2; ++e)
		for (int i = 0; i < pixels; ++i)
		{
			const float * c = rgb + e * 3 * pixels + i;
			auto * dst = image.data() + ((e * size + i / size) * 6 * size + i % size) * 3;
			for (int j = 0; j < 3; ++j)
				dst[j] = uint8_t(c[j * pixels]);
			const auto & s = data[e * pixels + i];
			auto motion = [&](vector2 mv) {
				dst += 3 * size;
				if (!s.valid())
				{
					dst[0] = dst[2] = 255;
					dst[1] = 0;
					return;
				}
				dst[0] = uint8_t(std::clamp(128.f + mv.x * size * 4, 0.f, 255.f));
				dst[1] = uint8_t(std::clamp(128.f + mv.y * size * 4, 0.f, 255.f));
				dst[2] = 128;
			};
			motion(s.total);
			motion(s.camera);
			motion(s.residual);
			dst += 3 * size;
			dst[0] = dst[1] = uint8_t(std::clamp(s.uncertainty * 64.f, 0.f, 255.f));
			dst[2] = 255 - dst[0];
			motion(s.filtered());
		}
	const std::string stem = std::format("flow-{}-{}", prev.id, cur.id);
	std::ofstream file(dir / (stem + ".ppm"), std::ios::binary | std::ios::noreplace);
	if (!file)
		throw std::runtime_error("cannot create a new flow dump, use an empty writable directory");
	file << "P6\n"
	     << 6 * size << " " << 2 * size << "\n255\n";
	if (!file.write(reinterpret_cast<const char *>(image.data()), image.size()))
		throw std::runtime_error("cannot write flow dump");

	std::ofstream meta(dir / (stem + ".txt"), std::ios::binary | std::ios::noreplace);
	if (!meta)
		throw std::runtime_error("cannot create a new flow dump metadata file, use an empty writable directory");

	meta << std::format("frame_id={} prev_frame_id={} depth_ref={} epoch={} mode={} size={}\n",
	                    cur.id, prev.id,
	                    d.reference ? std::to_string(*d.reference) : "none",
	                    cur.epoch, pipelined ? "parallel" : "serial", size);
	meta << std::format("squashed={} alpha={} interval_ms={:.3f} app_display_time_ns={} predicted_display_time_ns={}\n",
	                    cur.squashed ? 1 : 0, cur.alpha ? 1 : 0, interval_ms,
	                    cur.app_display_time_ns, cur.predicted_display_time_ns);
	meta << std::format("prev_app_display_time_ns={} prev_predicted_display_time_ns={}\n",
	                    prev.app_display_time_ns, prev.predicted_display_time_ns);
	meta << std::format("depth_dims={}x{} format={} precision={} flags=0x{:02x} near_z=({:.6f}, {:.6f}) far_z=({:.6f}, {:.6f})\n",
	                    d.width, d.height, static_cast<int>(d.format), d.precision, d.flags,
	                    d.near_z[0], d.near_z[1], d.far_z[0], d.far_z[1]);
	format_pose(meta, "delta", d.delta);

	const Eigen::Isometry3d delta_iso = pose_isometry(d.delta);
	std::array<turn_metrics, 2> turn{};
	std::array<rel_motion, 2> total_rel{}, head_rel{};
	static constexpr std::array<const char *, 4> bin_labels{"[1,3)", "[3,8)", "[8,16)", "[16,inf)"};
	for (int e = 0; e < 2; ++e)
	{
		format_pose(meta, e == 0 ? "cur_pose_e0" : "cur_pose_e1", cur.pose[e]);
		format_pose(meta, e == 0 ? "prev_pose_e0" : "prev_pose_e1", prev.pose[e]);
		format_fov(meta, e == 0 ? "cur_fov_e0" : "cur_fov_e1", cur.fov[e]);
		format_fov(meta, e == 0 ? "prev_fov_e0" : "prev_fov_e1", prev.fov[e]);
		const Eigen::Isometry3d cur_iso = pose_isometry(cur.pose[e]);
		const Eigen::Isometry3d prev_iso = pose_isometry(prev.pose[e]);
		head_rel[e] = compute_rel_motion(prev_iso.inverse() * cur_iso);
		total_rel[e] = compute_rel_motion(prev_iso.inverse() * delta_iso * cur_iso);
		turn[e] = summarize_turn(std::span<const sample>(data).subspan(e * pixels, pixels), size);
		const auto & t = turn[e];
		const double raw_opp_pct = t.raw_moving_3px ? 100.0 * t.raw_opposite_3px / t.raw_moving_3px : 0.0;
		const double kept_opp_pct = t.kept_moving_3px ? 100.0 * t.kept_opposite_3px / t.kept_moving_3px : 0.0;
		meta << std::format("eye{} head_rot_deg={:.4f} head_trans_m={:.5f} total_rot_deg={:.4f} total_trans_m={:.5f}\n",
		                    e, head_rel[e].rot_deg, head_rel[e].trans_m, total_rel[e].rot_deg, total_rel[e].trans_m);
		meta << std::format("eye{} valid={} cam_gt_3px={} raw_moving_3px={} raw_opp_3px={}({:.2f}%) kept_moving_3px={} kept_opp_3px={}({:.2f}%)\n",
		                    e, t.valid_count, t.cam_gt_3px,
		                    t.raw_moving_3px, t.raw_opposite_3px, raw_opp_pct,
		                    t.kept_moving_3px, t.kept_opposite_3px, kept_opp_pct);
		meta << std::format("eye{} over_3px: n={} med_cam={:.3f} med_tot={:.3f} med_res={:.3f} med_ratio={:.4f} med_perp={:.3f}\n",
		                    e, t.over_3px.count, t.over_3px.median_camera_px, t.over_3px.median_total_px,
		                    t.over_3px.median_residual_px, t.over_3px.median_scale_ratio, t.over_3px.median_perp_px);
		for (size_t b = 0; b < bin_labels.size(); ++b)
		{
			const auto & bin = t.bins[b];
			meta << std::format("eye{} bin{}: n={} med_cam={:.3f} med_tot={:.3f} med_res={:.3f} med_ratio={:.4f} med_perp={:.3f}\n",
			                    e, bin_labels[b], bin.count, bin.median_camera_px, bin.median_total_px,
			                    bin.median_residual_px, bin.median_scale_ratio, bin.median_perp_px);
		}
	}
	if (!meta.flush())
		throw std::runtime_error("cannot write flow dump metadata");

	auto opp_pct = [](unsigned opp, unsigned mov) { return mov ? 100.0 * opp / mov : 0.0; };
	U_LOG_I("SpaceWarp flow dump %s: ref=%s app_t=%ld pred_t=%ld rot_deg=%.2f/%.2f e0(ratio=%.3f opp=%.1f%%/%.1f%%) e1(ratio=%.3f opp=%.1f%%/%.1f%%)",
	        stem.c_str(),
	        d.reference ? std::to_string(*d.reference).c_str() : "none",
	        static_cast<long>(cur.app_display_time_ns),
	        static_cast<long>(cur.predicted_display_time_ns),
	        total_rel[0].rot_deg, total_rel[1].rot_deg,
	        turn[0].over_3px.median_scale_ratio, opp_pct(turn[0].raw_opposite_3px, turn[0].raw_moving_3px), opp_pct(turn[0].kept_opposite_3px, turn[0].kept_moving_3px),
	        turn[1].over_3px.median_scale_ratio, opp_pct(turn[1].raw_opposite_3px, turn[1].raw_moving_3px), opp_pct(turn[1].kept_opposite_3px, turn[1].kept_moving_3px));
}

struct stats_collector
{
	std::mutex mutex;
	std::atomic<uint64_t> pairs_total{0};
	std::atomic<uint64_t> analyzed_total{0};
	std::atomic<uint64_t> dropped_slot_total{0};
	std::atomic<uint64_t> dropped_infer_total{0};
	std::atomic<uint64_t> dropped_post_total{0};
	std::atomic<uint64_t> history_skip_total{0};
	std::atomic<uint64_t> rejected_total{0};
	std::atomic<uint64_t> missing_total{0};
	std::atomic<uint64_t> over_budget_total{0};

	std::atomic<unsigned> win_dropped_slot{0};
	std::atomic<unsigned> win_dropped_infer{0};
	std::atomic<unsigned> win_dropped_post{0};

	clock_type::time_point session_start{};
	clock_type::time_point session_end{};
	clock_type::time_point window_last{};
	bool started = false;
	bool pipelined = true;
	uint64_t win_pixels = 0;

	unsigned win_pairs = 0;
	unsigned win_analyzed = 0;
	unsigned win_missing = 0;
	unsigned win_rejected = 0;
	unsigned win_history_skip = 0;
	unsigned win_over_budget = 0;
	uint64_t win_valid = 0;
	uint64_t win_moving = 0;
	uint64_t win_flat = 0;
	uint64_t win_mismatch = 0;
	uint64_t win_uncertain = 0;

	timings win_capture_ms, win_interval, win_publish, win_queue, win_copy, win_stereo;
	timings win_post_q, win_depth_wait, win_wakeup, win_project, win_filter, win_post, win_total;

	timings ses_publish{.limit = kMaxSessionSamples};
	timings ses_queue{.limit = kMaxSessionSamples};
	timings ses_copy{.limit = kMaxSessionSamples};
	timings ses_stereo{.limit = kMaxSessionSamples};
	timings ses_post_q{.limit = kMaxSessionSamples};
	timings ses_depth_wait{.limit = kMaxSessionSamples};
	timings ses_post{.limit = kMaxSessionSamples};
	timings ses_total{.limit = kMaxSessionSamples};

	std::ofstream csv;
	bool csv_enabled = false;
	std::string csv_path;

	void init(bool is_pipelined, const char * path)
	{
		std::lock_guard lock(mutex);
		pipelined = is_pipelined;
		const auto now = clock_type::now();
		session_start = session_end = window_last = now;
		started = true;
		if (path && *path)
		{
			csv_path = path;
			std::filesystem::path p(csv_path);
			if (p.has_parent_path())
			{
				std::error_code ec;
				std::filesystem::create_directories(p.parent_path(), ec);
				if (ec)
					U_LOG_W("SpaceWarp flow CSV directory create failed (%s): %s", csv_path.c_str(), ec.message().c_str());
			}
			csv.open(csv_path, std::ios::out | std::ios::trunc);
			if (csv)
			{
				csv << "t_s,epoch,mode,frame_id,prev_id,depth_ref,status,capture_gpu_ms,interval_ms,publish_ms,queue_ms,copy_ms,stereo_ms,post_queue_ms,depth_wait_ms,wakeup_ms,project_ms,filter_ms,post_ms,total_ms,valid_pct,moving_pct,flat_pct,mismatch_pct,kept_pct,flow_size,budget_ms\n";
				csv_enabled = true;
			}
			else
			{
				U_LOG_W("SpaceWarp flow CSV disabled: cannot open %s", csv_path.c_str());
			}
		}
	}

	void record_pair()
	{
		++pairs_total;
		std::lock_guard lock(mutex);
		++win_pairs;
	}

	double record_event(const stage_metrics & m)
	{
		const std::string_view st(m.status);
		const int pixels = m.cur.flow_size * m.cur.flow_size;
		if (st == "history_skip")
		{
			++history_skip_total;
		}
		else if (st == "no_depth")
		{
			++missing_total;
		}
		else if (st == "rejected")
		{
			++rejected_total;
		}
		else if (st == "analyzed")
		{
			++analyzed_total;
			if (m.total_ms > m.cur.budget_ms)
				++over_budget_total;
		}

		std::lock_guard lock(mutex);
		const auto now = clock_type::now();
		if (!started)
		{
			session_start = window_last = now;
			started = true;
		}
		session_end = now;

		if (st == "history_skip")
		{
			++win_history_skip;
		}
		else if (st == "no_depth")
		{
			++win_missing;
		}
		else if (st == "rejected")
		{
			++win_rejected;
		}
		else if (st == "analyzed")
		{
			++win_analyzed;
			if (m.total_ms > m.cur.budget_ms)
				++win_over_budget;
			win_pixels += 2 * pixels;
			win_valid += m.valid;
			win_moving += m.moving;
			win_flat += m.flat;
			win_mismatch += m.mismatch;
			win_uncertain += m.uncertain;
			win_wakeup.push(m.wakeup_ms);
			win_project.push(m.project_ms);
			win_filter.push(m.filter_ms);
			win_post.push(m.post_ms);
			win_total.push(m.total_ms);
			ses_post.push(m.post_ms);
			ses_total.push(m.total_ms);
		}

		win_capture_ms.push(m.capture_ms);
		win_interval.push(m.interval_ms);
		win_publish.push(m.publish_ms);
		win_queue.push(m.queue_ms);
		win_copy.push(m.copy_ms);
		ses_publish.push(m.publish_ms);
		ses_queue.push(m.queue_ms);
		ses_copy.push(m.copy_ms);
		if (m.has_stereo)
		{
			win_stereo.push(m.stereo_ms);
			ses_stereo.push(m.stereo_ms);
		}
		if (m.has_post_queue)
		{
			win_post_q.push(m.post_queue_ms);
			ses_post_q.push(m.post_queue_ms);
		}
		if (m.has_depth_wait)
		{
			win_depth_wait.push(m.depth_wait_ms);
			ses_depth_wait.push(m.depth_wait_ms);
		}

		double valid_pct = 0, moving_pct = 0, flat_pct = 0, mismatch_pct = 0, kept_pct = 0;
		if (st == "analyzed")
		{
			valid_pct = 100.0 * m.valid / std::max(1, 2 * pixels);
			const double inv_valid = 100.0 / std::max<uint64_t>(1, m.valid);
			moving_pct = m.moving * inv_valid;
			flat_pct = m.flat * inv_valid;
			mismatch_pct = m.mismatch * inv_valid;
			kept_pct = (m.moving - m.flat - m.mismatch - m.uncertain) * inv_valid;
		}
		if (csv_enabled)
		{
			const double t_s = std::chrono::duration<double>(now - session_start).count();
			csv << std::format("{:.6f},{},{},{},{},{},{},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{:.2f},{:.2f},{:.2f},{:.2f},{:.2f},{},{:.3f}\n",
			                   t_s, m.cur.epoch, pipelined ? "parallel" : "serial",
			                   m.cur.id, m.prev.id, m.depth_ref, m.status,
			                   m.capture_ms, m.interval_ms, m.publish_ms, m.queue_ms,
			                   m.copy_ms, m.has_stereo ? m.stereo_ms : 0.f,
			                   m.has_post_queue ? m.post_queue_ms : 0.f,
			                   m.has_depth_wait ? m.depth_wait_ms : 0.f,
			                   m.wakeup_ms, m.project_ms, m.filter_ms,
			                   m.post_ms, m.total_ms,
			                   valid_pct, moving_pct, flat_pct, mismatch_pct, kept_pct, m.cur.flow_size, m.cur.budget_ms);
			if (!csv)
			{
				U_LOG_W("SpaceWarp flow CSV disabled after write error on %s", csv_path.c_str());
				csv_enabled = false;
				csv.close();
			}
		}

		if (now - window_last >= 2s)
			return log_window_locked(now);
		return 0.0;
	}

	double log_window_locked(clock_type::time_point now)
	{
		const double win_s = std::max(1e-3, std::chrono::duration<double>(now - window_last).count());
		const unsigned d_slot = win_dropped_slot.exchange(0);
		const unsigned d_infer = win_dropped_infer.exchange(0);
		const unsigned d_post = win_dropped_post.exchange(0);
		const unsigned d_all = d_slot + d_infer + d_post;
		const double over_pct = win_analyzed ? 100.0 * win_over_budget / win_analyzed : 0.0;
		const double valid_pct = 100.0 * win_valid / std::max<uint64_t>(1, win_pixels);
		const double moving_pct = 100.0 * win_moving / std::max<uint64_t>(1, win_valid);
		const double inv_valid = 100.0 / std::max<uint64_t>(1, win_valid);

		U_LOG_I("SpaceWarp flow 2A: mode=%s pairs=%u analyzed=%u fps=%.1f over_frame=%u(%.1f%%) no_depth=%u rejected=%u drop=%u(%u/%u/%u) valid=%.1f%% residual>0.5px=%.1f%% ms(p50/p95) capture_gpu=%s interval=%s copy=%s stereo=%s post=%s total(p50/p95/p99)=%s",
		        pipelined ? "parallel" : "serial",
		        win_pairs, win_analyzed, win_analyzed / win_s,
		        win_over_budget, over_pct,
		        win_missing, win_rejected,
		        d_all, d_slot, d_infer, d_post,
		        valid_pct, moving_pct,
		        win_capture_ms.report_p50_p95().c_str(),
		        win_interval.report_p50_p95().c_str(),
		        win_copy.report_p50_p95().c_str(),
		        win_stereo.report_p50_p95().c_str(),
		        win_post.report_p50_p95().c_str(),
		        win_total.report_p50_p95_p99().c_str());
		U_LOG_I("SpaceWarp flow detail: history_skip=%u flat=%.1f%% mismatch=%.1f%% unc=%.1f%% kept=%.1f%% ms(p50/p95) publish=%s queue=%s post_q=%s depth_wait=%s wakeup=%s project=%s filter=%s",
		        win_history_skip,
		        win_flat * inv_valid,
		        win_mismatch * inv_valid,
		        win_uncertain * inv_valid,
		        (win_moving - win_flat - win_mismatch - win_uncertain) * inv_valid,
		        win_publish.report_p50_p95().c_str(),
		        win_queue.report_p50_p95().c_str(),
		        win_post_q.report_p50_p95().c_str(),
		        win_depth_wait.report_p50_p95().c_str(),
		        win_wakeup.report_p50_p95().c_str(),
		        win_project.report_p50_p95().c_str(),
		        win_filter.report_p50_p95().c_str());

		win_pairs = win_analyzed = win_missing = win_rejected = win_history_skip = win_over_budget = 0;
		win_pixels = win_valid = win_moving = win_flat = win_mismatch = win_uncertain = 0;
		window_last = now;
		if (csv_enabled)
			csv.flush();
		return win_s;
	}

	capture::counters counters_snapshot() const
	{
		const uint64_t ds = dropped_slot_total.load();
		const uint64_t di = dropped_infer_total.load();
		const uint64_t dp = dropped_post_total.load();
		return {
		        .analyzed = analyzed_total.load(),
		        .dropped = ds + di + dp,
		        .dropped_slot = ds,
		        .dropped_infer = di,
		        .dropped_post = dp,
		        .history_skip = history_skip_total.load(),
		        .rejected = rejected_total.load(),
		        .no_depth = missing_total.load(),
		        .over_budget = over_budget_total.load(),
		};
	}

	capture::summary_stats summary_snapshot()
	{
		std::lock_guard lock(mutex);
		const auto end = started ? session_end : clock_type::now();
		return {
		        .pipelined = pipelined,
		        .elapsed_s = started ? std::max(0.0, std::chrono::duration<double>(end - session_start).count()) : 0.0,
		        .pairs = pairs_total.load(),
		        .counts = counters_snapshot(),
		        .publish = ses_publish.percentiles(),
		        .queue = ses_queue.percentiles(),
		        .copy = ses_copy.percentiles(),
		        .stereo = ses_stereo.percentiles(),
		        .post_queue = ses_post_q.percentiles(),
		        .depth_wait = ses_depth_wait.percentiles(),
		        .post = ses_post.percentiles(),
		        .total = ses_total.percentiles(),
		};
	}

	double log_session_summary()
	{
		std::lock_guard lock(mutex);
		const auto c = counters_snapshot();
		const uint64_t pairs = pairs_total.load();
		if (pairs == 0 && c.analyzed == 0 && c.dropped == 0 && c.history_skip == 0 && c.no_depth == 0 && c.rejected == 0)
		{
			if (csv_enabled)
				csv.flush();
			return 0.0;
		}
		const double elapsed = started ? std::max(1e-3, std::chrono::duration<double>(session_end - session_start).count()) : 0.0;
		const double fps = elapsed > 0.0 ? c.analyzed / elapsed : 0.0;
		const double over_pct = c.analyzed ? 100.0 * c.over_budget / c.analyzed : 0.0;
		U_LOG_I("SpaceWarp flow summary (mode=%s, %.2fs): pairs=%lu analyzed=%lu fps=%.2f over_frame=%lu/%lu(%.2f%%) drop=%lu(%lu/%lu/%lu) history_skip=%lu no_depth=%lu rejected=%lu",
		        pipelined ? "parallel" : "serial", elapsed,
		        pairs, c.analyzed, fps,
		        c.over_budget, c.analyzed, over_pct,
		        c.dropped, c.dropped_slot, c.dropped_infer, c.dropped_post,
		        c.history_skip, c.no_depth, c.rejected);
		U_LOG_I("SpaceWarp flow summary ms(p50/p95/p99): publish=%s queue=%s copy=%s stereo=%s post_q=%s depth_wait=%s post=%s total=%s",
		        format_p50_p95_p99(ses_publish.percentiles(), !ses_publish.empty()).c_str(),
		        format_p50_p95_p99(ses_queue.percentiles(), !ses_queue.empty()).c_str(),
		        format_p50_p95_p99(ses_copy.percentiles(), !ses_copy.empty()).c_str(),
		        format_p50_p95_p99(ses_stereo.percentiles(), !ses_stereo.empty()).c_str(),
		        format_p50_p95_p99(ses_post_q.percentiles(), !ses_post_q.empty()).c_str(),
		        format_p50_p95_p99(ses_depth_wait.percentiles(), !ses_depth_wait.empty()).c_str(),
		        format_p50_p95_p99(ses_post.percentiles(), !ses_post.empty()).c_str(),
		        format_p50_p95_p99(ses_total.percentiles(), !ses_total.empty()).c_str());
		if (csv_enabled)
		{
			csv.flush();
			csv.close();
			csv_enabled = false;
		}
		return elapsed;
	}
};

struct dump_state
{
	const char * dir = nullptr;
	filter_params filter_cfg{};
	unsigned dumps = 0;
	unsigned counter = 0;
	unsigned skip = 0;
};
} // namespace

struct capture::impl
{
	vk_bundle & vk;
	vk::raii::Sampler sampler;
	vk::raii::DescriptorSetLayout layout = nullptr;
	vk::raii::PipelineLayout pipeline_layout = nullptr;
	vk::raii::Pipeline pipeline = nullptr;
	vk::raii::DescriptorPool pool = nullptr;
	const model_info shape;
	// Allocate for the larger model once. Jobs carry their own active extent.
	const size_t bytes = 6 * shape.pixels() * sizeof(float);
	const bool pipelined = [] {
		const char * v = std::getenv("WIVRN_FLOW_PIPELINE");
		return !v || std::string_view(v) != "0";
	}();
	std::array<slot, rgb_history::capacity> slots;
	rgb_history history;
	clock_type::time_point last_capture{};
	int recording = -1;
	std::mutex mutex;
	std::condition_variable_any cv;
	std::shared_ptr<depth_cache> cache = std::make_shared<depth_cache>();
	std::atomic<uint64_t> epoch{0};
	std::atomic<bool> ready{false};
	bool high_refresh_ready = false; // Published by the worker via ready.
	int active_size = 0;
	bool active = false;
	bool requested = false;

	stats_collector stats;
	dump_state dump_cfg;
	sender tx;

	std::mutex post_mutex;
	std::condition_variable_any post_cv;
	post_mailbox mailbox;
	std::vector<post_job> jobs;
	std::vector<sample> output;
	std::unique_ptr<stereo_worker> post_worker;
	std::jthread post_thread;
	std::jthread worker;

	impl(vk_bundle & vk, const char * model) :
	        vk(vk), sampler(vk.device, vk::SamplerCreateInfo{.magFilter = vk::Filter::eLinear, .minFilter = vk::Filter::eLinear, .addressModeU = vk::SamplerAddressMode::eClampToEdge, .addressModeV = vk::SamplerAddressMode::eClampToEdge}), shape(inspect_model(model))
	{
		std::array bindings{
		        vk::DescriptorSetLayoutBinding{.binding = 0, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 2, .stageFlags = vk::ShaderStageFlagBits::eCompute},
		        vk::DescriptorSetLayoutBinding{.binding = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .descriptorCount = 1, .stageFlags = vk::ShaderStageFlagBits::eCompute}};
		layout = vk::raii::DescriptorSetLayout(vk.device, vk::DescriptorSetLayoutCreateInfo{.bindingCount = 2, .pBindings = bindings.data()});
		vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute, .size = sizeof(constants)};
		pipeline_layout = vk::raii::PipelineLayout(vk.device, vk::PipelineLayoutCreateInfo{.setLayoutCount = 1, .pSetLayouts = &*layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &range});
		auto shader = vk.load_shader("flow_rgb");
		pipeline = vk::raii::Pipeline(vk.device, nullptr, vk::ComputePipelineCreateInfo{.stage = {.stage = vk::ShaderStageFlagBits::eCompute, .module = *shader, .pName = "main"}, .layout = *pipeline_layout});
		const uint32_t count = slots.size();
		std::array sizes{vk::DescriptorPoolSize{vk::DescriptorType::eCombinedImageSampler, 2 * count},
		                 vk::DescriptorPoolSize{vk::DescriptorType::eStorageBuffer, count}};
		pool = vk::raii::DescriptorPool(vk.device, vk::DescriptorPoolCreateInfo{.maxSets = count, .poolSizeCount = 2, .pPoolSizes = sizes.data()});
		for (auto & s: slots)
		{
			s.set = vk.device.allocateDescriptorSets(vk::DescriptorSetAllocateInfo{.descriptorPool = *pool, .descriptorSetCount = 1, .pSetLayouts = &*layout})[0].release();
			s.buffer = buffer_allocation(vk.device, vk::BufferCreateInfo{.size = bytes, .usage = vk::BufferUsageFlagBits::eStorageBuffer}, VmaAllocationCreateInfo{.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT, .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST}, "flow RGB");
			s.buffer.map();
			vk::DescriptorBufferInfo out{.buffer = s.buffer, .range = bytes};
			vk.device.updateDescriptorSets(vk::WriteDescriptorSet{.dstSet = s.set, .dstBinding = 1, .descriptorCount = 1, .descriptorType = vk::DescriptorType::eStorageBuffer, .pBufferInfo = &out}, {});
		}
		auto props = vk.physical_device.getProperties2<vk::PhysicalDeviceProperties2, vk::PhysicalDeviceIDProperties>();
		device_uuid uuid;
		std::ranges::copy(props.get<vk::PhysicalDeviceIDProperties>().deviceUUID, uuid.begin());
		if (props.get<vk::PhysicalDeviceProperties2>().properties.deviceType == vk::PhysicalDeviceType::eCpu)
			throw std::runtime_error("refusing software Vulkan for live flow");
		stats.pipelined = pipelined;
		worker = std::jthread([this, uuid, path = std::filesystem::path(model)](std::stop_token stop) {
			try
			{
				run(stop, uuid, path);
			}
			catch (const std::exception & e)
			{
				ready = false;
				cache->active = false;
				U_LOG_W("SpaceWarp flow disabled: %s", e.what());
			}
		});
	}

	~impl()
	{
		// Stop and join Stage 1 before stopping Stage 2 so Stage 1 cannot
		// concurrently spawn post_thread or publish jobs during teardown.
		worker.request_stop();
		cv.notify_all();
		if (worker.joinable())
			worker.join();
		post_thread.request_stop();
		post_cv.notify_all();
		cache->notify_all();
		if (post_thread.joinable())
			post_thread.join();
		const double elapsed = stats.log_session_summary();
		tx.log_summary(elapsed);
	}

	void init_jobs()
	{
		const size_t n = pipelined ? static_cast<size_t>(post_mailbox::capacity) : 1u;
		const int pixels = shape.pixels();
		jobs.resize(n);
		for (auto & j: jobs)
		{
			j.rgb.resize(6 * pixels);
			j.old.resize(6 * pixels);
			j.left.resize(6 * pixels);
			if (pipelined)
				j.right.resize(6 * pixels);
		}
		output.resize(2 * pixels);
		post_worker = std::make_unique<stereo_worker>();
	}

	void process_post_job(const post_job & job, std::span<const float> right_pred, float post_queue_ms, std::stop_token stop);
	void run_post(std::stop_token stop);
	void run(std::stop_token stop, const device_uuid & uuid, const std::filesystem::path & model);
};

capture::capture(vk_bundle & vk, const char * model) : state(std::make_unique<impl>(vk, model)) {}
capture::~capture() = default;
capture::counters capture::statistics() const
{
	return state->stats.counters_snapshot();
}
capture::summary_stats capture::summary() const
{
	return state->stats.summary_snapshot();
}
sender::stats capture::tx_statistics() const
{
	return state->tx.get_stats();
}
void capture::set_sink(flow_sink_fn sink)
{
	state->tx.set_sink(std::move(sink));
}
void capture::reset()
{
	std::optional<discarded_job> discarded;
	{
		std::scoped_lock lock(state->mutex, state->post_mutex, state->cache->mutex);
		++state->epoch;
		state->history.reset();
		const int dropped_idx = state->mailbox.reset();
		if (dropped_idx >= 0)
			discarded = snapshot_job(state->jobs[dropped_idx]);
		state->cache->frames.clear();
	}
	state->cache->notify_all();
	if (discarded)
	{
		const double win_s = state->stats.record_event({
		        .status = "rejected",
		        .cur = discarded->cur,
		        .prev = discarded->prev,
		        .capture_ms = discarded->capture_ms,
		        .interval_ms = discarded->interval_ms,
		        .publish_ms = discarded->publish_ms,
		        .queue_ms = discarded->queue_ms,
		        .copy_ms = discarded->copy_ms,
		        .has_stereo = true,
		        .stereo_ms = discarded->stereo_ms,
		});
		if (win_s > 0.0)
			state->tx.log_window(win_s);
	}
}

depth_sink_fn capture::observe(depth_sink_fn sink)
{
	return [cache = state->cache, send = std::move(sink)](const encoded_depth_frame & f) {
		if (send)
			send(f);
		cache->push(f);
	};
}

bool capture::record(vk::raii::CommandBuffer & cmd, frame info, const std::array<vk::ImageView, 2> & src, const std::array<xrt_rect, 2> & rect, bool flip_y, float app_fps, uint32_t fps_divider)
{
	auto & s = *state;
	if (fps_divider <= 1 || !std::isfinite(app_fps) || app_fps <= 0.f)
	{
		if (s.active)
			reset();
		s.active = false;
		s.cache->active = false;
		return false;
	}
	if (!s.active)
	{
		s.active = true;
		{
			std::lock_guard lock(s.mutex);
			s.requested = true;
		}
		s.cv.notify_one();
	}
	if (!s.ready)
		return false;
	if (s.recording >= 0)
	{
		// Previous submit timed out. Never recycle a potentially in-flight slot.
		s.cache->active = false;
		s.ready = false;
		U_LOG_W("SpaceWarp flow disabled after compositor timeout");
		return false;
	}
	const float display_hz = app_fps * fps_divider;
	info.flow_size = display_hz >= 120.f && s.high_refresh_ready ? high_refresh_size : s.shape.size;
	info.budget_ms = 1000.f / app_fps;
	if (s.active_size != info.flow_size)
	{
		// A frame pair must use the same RGB layout and pixel scale.
		if (s.active_size)
			reset();
		s.active_size = info.flow_size;
		U_LOG_I("SpaceWarp flow: display %.2f Hz, app %.2f fps, SEA-RAFT %dx%d", display_hz, app_fps, info.flow_size, info.flow_size);
	}
	s.cache->active = true;
	constants pc{};
	std::array<vk::DescriptorImageInfo, 2> images;
	for (int i = 0; i < 2; ++i)
	{
		if (!rect[i].extent.w || !rect[i].extent.h)
			return false;
		auto & r = pc.rect[i];
		r[0] = rect[i].offset.w;
		r[1] = rect[i].offset.h + (flip_y ? rect[i].extent.h : 0);
		r[2] = rect[i].extent.w;
		r[3] = flip_y ? -rect[i].extent.h : rect[i].extent.h;
		images[i] = {.sampler = *s.sampler, .imageView = src[i], .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal};
	}
	{
		std::lock_guard lock(s.mutex);
		s.recording = s.history.writable();
		info.epoch = s.epoch.load();
	}
	if (s.recording < 0)
	{
		++s.stats.win_dropped_slot;
		++s.stats.dropped_slot_total;
		return false;
	}
	auto * it = &s.slots[s.recording];
	it->info = info;
	it->start = clock_type::now();
	it->interval_ms = std::chrono::duration<float, std::milli>(it->start - s.last_capture).count();
	s.last_capture = it->start;
	s.vk.device.updateDescriptorSets(vk::WriteDescriptorSet{.dstSet = it->set, .dstBinding = 0, .descriptorCount = 2, .descriptorType = vk::DescriptorType::eCombinedImageSampler, .pImageInfo = images.data()}, {});
	cmd.bindPipeline(vk::PipelineBindPoint::eCompute, *s.pipeline);
	cmd.bindDescriptorSets(vk::PipelineBindPoint::eCompute, *s.pipeline_layout, 0, it->set, {});
	cmd.pushConstants<constants>(*s.pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0, pc);
	cmd.dispatch(info.flow_size / 8, info.flow_size / 8, 2);
	vk::BufferMemoryBarrier2 host{.srcStageMask = vk::PipelineStageFlagBits2::eComputeShader, .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite, .dstStageMask = vk::PipelineStageFlagBits2::eHost, .dstAccessMask = vk::AccessFlagBits2::eHostRead, .buffer = it->buffer, .size = s.bytes};
	cmd.pipelineBarrier2({.bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &host});
	return true;
}

void capture::complete(float capture_us)
{
	auto & s = *state;
	{
		std::lock_guard lock(s.mutex);
		const int index = std::exchange(s.recording, -1);
		auto & current = s.slots[index];
		if (current.info.epoch != s.epoch.load())
			return;
		current.capture_us = capture_us;
		current.published = clock_type::now();
		if (s.history.publish(index))
		{
			++s.stats.win_dropped_infer;
			++s.stats.dropped_infer_total;
		}
	}
	s.cv.notify_one();
}

void capture::impl::process_post_job(const post_job & job, std::span<const float> right_pred, float post_queue_ms, std::stop_token stop)
{
	auto make_metrics = [&](const char * status, int64_t depth_ref = -1, bool has_dw = false, float dw_ms = 0.f) {
		return stage_metrics{
		        .status = status,
		        .cur = job.cur,
		        .prev = job.prev,
		        .depth_ref = depth_ref,
		        .capture_ms = job.capture_ms,
		        .interval_ms = job.interval_ms,
		        .publish_ms = job.publish_ms,
		        .queue_ms = job.queue_ms,
		        .copy_ms = job.copy_ms,
		        .has_stereo = true,
		        .stereo_ms = job.stereo_ms,
		        .has_post_queue = pipelined,
		        .post_queue_ms = post_queue_ms,
		        .has_depth_wait = has_dw,
		        .depth_wait_ms = dw_ms,
		};
	};

	if (job.cur.epoch != epoch.load())
	{
		if (const double win_s = stats.record_event(make_metrics("rejected")); win_s > 0.0)
			tx.log_window(win_s);
		return;
	}

	auto start = clock_type::now();
	auto [status, d] = cache->take(job.cur.id, job.cur.epoch, epoch, stop);
	const float depth_wait_ms = milliseconds(clock_type::now() - start);
	if (status == depth_cache::take_status::stale_or_stopped)
	{
		if (!stop.stop_requested())
			if (const double win_s = stats.record_event(make_metrics("rejected", -1, true, depth_wait_ms)); win_s > 0.0)
				tx.log_window(win_s);
		return;
	}
	if (status == depth_cache::take_status::timeout || !d)
	{
		if (const double win_s = stats.record_event(make_metrics("no_depth", -1, true, depth_wait_ms)); win_s > 0.0)
			tx.log_window(win_s);
		return;
	}

	const int64_t depth_ref = d->reference ? static_cast<int64_t>(*d->reference) : -1;
	if (!matches(job.cur, job.prev, *d) || job.cur.epoch != epoch.load())
	{
		if (const double win_s = stats.record_event(make_metrics("rejected", depth_ref, true, depth_wait_ms)); win_s > 0.0)
			tx.log_window(win_s);
		return;
	}

	bool want_dump = false;
	if (dump_cfg.dir && dump_cfg.dumps < 20)
	{
		if (dump_cfg.counter >= dump_cfg.skip && (dump_cfg.counter - dump_cfg.skip) % 45 == 0)
			want_dump = true;
		++dump_cfg.counter;
	}

	const bool need_uncertainty = want_dump || dump_cfg.filter_cfg.max_uncertainty > 0.f;
	start = clock_type::now();
	struct eye_metrics
	{
		float wakeup, project, gate;
		counts stats;
	};
	const int size = job.cur.flow_size;
	const int pixels = size * size;
	output.resize(2 * pixels);
	std::array<eye_metrics, 2> measures;
	post_worker->run([&](int e) {
		auto & m = measures[e];
		const auto begin = clock_type::now();
		m.wakeup = milliseconds(begin - start);
		auto samples = std::span(output).subspan(e * pixels, pixels);
		const auto prediction = e == 0 ? std::span<const float>(job.left) : right_pred;
		analyze(job.cur, job.prev, *d, e, prediction.first(6 * pixels), samples, need_uncertainty);
		const auto projected = clock_type::now();
		m.project = milliseconds(projected - begin);
		m.stats = filter(samples, std::span(job.rgb).subspan(e * 3 * pixels, 3 * pixels), std::span(job.old).subspan(e * 3 * pixels, 3 * pixels), dump_cfg.filter_cfg);
		m.gate = milliseconds(clock_type::now() - projected);
	});
	const auto post_done = clock_type::now();
	const float post_ms = milliseconds(post_done - start);
	const float total_ms = milliseconds(post_done - job.captured);

	if (job.cur.epoch != epoch.load())
	{
		if (const double win_s = stats.record_event(make_metrics("rejected", depth_ref, true, depth_wait_ms)); win_s > 0.0)
			tx.log_window(win_s);
		return;
	}

	// Stage 2B optional independent send (no-op when WIVRN_FLOW_SEND=0).
	tx.submit(job.cur.id, job.prev.id, size, output, total_ms);

	stage_metrics m = make_metrics("analyzed", depth_ref, true, depth_wait_ms);
	m.analyzed = true;
	m.wakeup_ms = measures[0].wakeup;
	m.project_ms = std::max(measures[0].project, measures[1].project);
	m.filter_ms = std::max(measures[0].gate, measures[1].gate);
	m.post_ms = post_ms;
	m.total_ms = total_ms;
	for (const auto & em: measures)
	{
		m.valid += em.stats.valid;
		m.moving += em.stats.moving;
		m.flat += em.stats.flat;
		m.mismatch += em.stats.mismatch;
		m.uncertain += em.stats.uncertain;
	}
	if (const double win_s = stats.record_event(m); win_s > 0.0)
		tx.log_window(win_s);

	if (want_dump)
	{
		try
		{
			dump(dump_cfg.dir, job.cur, job.prev, *d, job.rgb.data(), output, size, pipelined, job.interval_ms);
			++dump_cfg.dumps;
		}
		catch (const std::exception & e)
		{
			U_LOG_W("SpaceWarp flow dumps disabled: %s", e.what());
			dump_cfg.dir = nullptr;
		}
	}
}

void capture::impl::run_post(std::stop_token stop)
{
	pthread_setname_np(pthread_self(), "flow_post_mgr");
	while (!stop.stop_requested())
	{
		int idx = -1;
		float post_queue_ms = 0.f;
		{
			std::unique_lock lock(post_mutex);
			if (!post_cv.wait(lock, stop, [&] { return mailbox.available(); }))
				break;
			idx = mailbox.take();
			post_queue_ms = milliseconds(clock_type::now() - jobs[idx].enqueued);
		}
		struct release_guard
		{
			std::mutex & mtx;
			post_mailbox & box;
			~release_guard()
			{
				std::lock_guard lock(mtx);
				box.release();
			}
		} guard{post_mutex, mailbox};
		process_post_job(jobs[idx], jobs[idx].right, post_queue_ms, stop);
	}
}

void capture::impl::run(std::stop_token stop, const device_uuid & uuid, const std::filesystem::path & model)
{
	pthread_setname_np(pthread_self(), "flow_2a");
	{
		std::unique_lock lock(mutex);
		if (!cv.wait(lock, stop, [&] { return requested; }))
			return;
	}
	network base_net(model, uuid);
	init_jobs();
	int write_idx = pipelined ? mailbox.initial_writer() : 0;

	auto warm = [&](network & net, int size) {
		auto zeros = std::span(jobs[write_idx].left).first(3 * size * size);
		for (int i = 0; i < 3 && !stop.stop_requested(); ++i)
			net.infer(zeros, zeros);
	};
	warm(base_net, shape.size);
	std::unique_ptr<network> high_refresh_net;
	if (shape.size > high_refresh_size && !stop.stop_requested())
	{
		// Keep both networks on the inference thread, including shader warmup.
		const auto base_dir = model.has_filename() ? model : model.parent_path();
		const auto path = base_dir.parent_path() / "sr_full_256_it1";
		try
		{
			const auto low = inspect_model(path);
			if (low.size != high_refresh_size || low.iterations != 1)
				throw std::runtime_error("expected SEA-RAFT 256 it1");
			auto candidate = std::make_unique<network>(path, uuid);
			warm(*candidate, low.size);
			high_refresh_net = std::move(candidate);
			high_refresh_ready = true;
		}
		catch (const std::exception & e)
		{
			U_LOG_W("SpaceWarp flow: cannot load %s (%s), keeping %d at high refresh rates", path.c_str(), e.what(), shape.size);
		}
	}
	dump_cfg.dir = std::getenv("WIVRN_FLOW_DUMP_DIR");
	dump_cfg.dumps = dump_cfg.counter = dump_cfg.skip = 0;
	if (const char * skip = std::getenv("WIVRN_FLOW_DUMP_SKIP"); skip && *skip)
	{
		char * end = nullptr;
		const unsigned long parsed = std::strtoul(skip, &end, 10);
		if (end != skip && *end == '\0')
			dump_cfg.skip = static_cast<unsigned>(std::min<unsigned long>(parsed, 1000000));
		else
			U_LOG_W("Ignoring invalid WIVRN_FLOW_DUMP_SKIP=%s", skip);
	}
	if (dump_cfg.dir && !*dump_cfg.dir)
		dump_cfg.dir = nullptr;
	if (dump_cfg.dir)
	{
		std::error_code ec;
		std::filesystem::create_directories(dump_cfg.dir, ec);
		if (ec)
		{
			U_LOG_W("SpaceWarp flow dumps disabled: %s", ec.message().c_str());
			dump_cfg.dir = nullptr;
		}
	}
	auto parse_env_float = [](const char * name, float def) {
		const char * v = std::getenv(name);
		if (!v || !*v)
			return def;
		char * end = nullptr;
		const float parsed = std::strtof(v, &end);
		return (end != v && std::isfinite(parsed)) ? parsed : def;
	};
	const auto * setting = std::getenv("WIVRN_FLOW_FILTER");
	dump_cfg.filter_cfg.enabled = !setting || std::string_view(setting) != "0";
	dump_cfg.filter_cfg.dead_zone_px = std::max(0.f, parse_env_float("WIVRN_FLOW_DEAD_ZONE_PX", 0.5f));
	dump_cfg.filter_cfg.rel_dead_zone = std::max(0.f, parse_env_float("WIVRN_FLOW_REL_DEAD_ZONE", 0.05f));
	dump_cfg.filter_cfg.max_uncertainty = std::max(0.f, parse_env_float("WIVRN_FLOW_MAX_UNCERTAINTY", 0.0f));
	const char * csv_env = std::getenv("WIVRN_FLOW_STATS_CSV");
	stats.init(pipelined, csv_env);
	U_LOG_I("SpaceWarp flow 2A/2B: SEA-RAFT %d it%d ready, mode=%s filter=%d(dz=%.2fpx rel=%.3f unc=%.2f) send=%d(div=%d step=%.3fpx max=%zuB age=%.1fms) dumps=%s dump_skip=%u csv=%s",
	        shape.size, shape.iterations, pipelined ? "parallel" : "serial",
	        dump_cfg.filter_cfg.enabled, dump_cfg.filter_cfg.dead_zone_px,
	        dump_cfg.filter_cfg.rel_dead_zone, dump_cfg.filter_cfg.max_uncertainty,
	        tx.send_enabled(), tx.grid_div(), tx.step_px(), tx.max_budget_bytes(), tx.max_age_ms(),
	        dump_cfg.dir ? dump_cfg.dir : "off", dump_cfg.skip,
	        stats.csv_enabled ? stats.csv_path.c_str() : "off");

	if (pipelined)
	{
		post_thread = std::jthread([this](std::stop_token pstop) {
			try
			{
				run_post(pstop);
			}
			catch (const std::exception & e)
			{
				ready = false;
				cache->active = false;
				U_LOG_W("SpaceWarp flow post disabled: %s", e.what());
			}
		});
	}

	ready = true;
	while (!stop.stop_requested())
	{
		rgb_history::pair indices;
		{
			std::unique_lock lock(mutex);
			if (!cv.wait(lock, stop, [&] { return history.available(); }))
				break;
			indices = history.take();
		}
		auto & job = jobs[write_idx];
		auto & current = slots[indices.current];
		auto & previous = slots[indices.previous];
		job.cur = current.info;
		const int pixels = job.cur.flow_size * job.cur.flow_size;
		job.prev = previous.info;
		job.captured = current.start;
		job.capture_ms = current.capture_us / 1000.f;
		job.interval_ms = current.interval_ms;
		job.publish_ms = milliseconds(current.published - current.start);
		job.queue_ms = milliseconds(clock_type::now() - current.published);

		const auto copy_start = clock_type::now();
		auto read = [&](slot & source, std::vector<float> & dest) {
			if (vmaInvalidateAllocation(vk_allocator::instance(), source.buffer, 0, bytes) != VK_SUCCESS)
				throw std::runtime_error("flow readback failed");
			std::copy_n(source.buffer.data<const float>(), 6 * pixels, dest.begin());
		};
		read(previous, job.old);
		read(current, job.rgb);
		{
			std::lock_guard lock(mutex);
			history.release();
		}
		job.copy_ms = milliseconds(clock_type::now() - copy_start);

		if (job.cur.epoch != epoch.load() || job.cur.epoch != job.prev.epoch || job.cur.id <= job.prev.id ||
		    job.cur.id - job.prev.id > 2 || job.cur.flow_size != job.prev.flow_size || job.cur.squashed != job.prev.squashed ||
		    job.cur.alpha != job.prev.alpha || job.interval_ms > 100.f)
		{
			if (const double win_s = stats.record_event({
			            .status = "history_skip",
			            .cur = job.cur,
			            .prev = job.prev,
			            .capture_ms = job.capture_ms,
			            .interval_ms = job.interval_ms,
			            .publish_ms = job.publish_ms,
			            .queue_ms = job.queue_ms,
			            .copy_ms = job.copy_ms,
			    });
			    win_s > 0.0)
				tx.log_window(win_s);
			continue;
		}

		const auto infer_start = clock_type::now();
		auto & net = high_refresh_net && job.cur.flow_size == high_refresh_size ? *high_refresh_net : base_net;
		auto infer_eye = [&](int offset) {
			return net.infer(std::span(job.rgb).subspan(offset, 3 * pixels), std::span(job.old).subspan(offset, 3 * pixels));
		};
		// The second extraction reuses ncnn's output buffer.
		std::ranges::copy(infer_eye(0), job.left.begin());
		const auto right = infer_eye(3 * pixels);
		if (pipelined)
			std::ranges::copy(right, job.right.begin());
		const auto infer_end = clock_type::now();
		job.stereo_ms = milliseconds(infer_end - infer_start);
		job.enqueued = infer_end;
		stats.record_pair();

		if (!pipelined)
		{
			if (job.cur.epoch != epoch.load())
			{
				if (const double win_s = stats.record_event({
				            .status = "rejected",
				            .cur = job.cur,
				            .prev = job.prev,
				            .capture_ms = job.capture_ms,
				            .interval_ms = job.interval_ms,
				            .publish_ms = job.publish_ms,
				            .queue_ms = job.queue_ms,
				            .copy_ms = job.copy_ms,
				            .has_stereo = true,
				            .stereo_ms = job.stereo_ms,
				    });
				    win_s > 0.0)
					tx.log_window(win_s);
			}
			else
			{
				process_post_job(job, right, 0.f, stop);
			}
			continue;
		}

		bool stale = false;
		std::optional<discarded_job> replaced;
		{
			std::lock_guard lock(post_mutex);
			if (job.cur.epoch != epoch.load())
			{
				stale = true;
			}
			else
			{
				const auto res = mailbox.publish(write_idx);
				if (res.replaced)
					replaced = snapshot_job(jobs[res.replaced_slot]);
				write_idx = res.next_writer;
			}
		}
		if (stale)
		{
			if (const double win_s = stats.record_event({
			            .status = "rejected",
			            .cur = job.cur,
			            .prev = job.prev,
			            .capture_ms = job.capture_ms,
			            .interval_ms = job.interval_ms,
			            .publish_ms = job.publish_ms,
			            .queue_ms = job.queue_ms,
			            .copy_ms = job.copy_ms,
			            .has_stereo = true,
			            .stereo_ms = job.stereo_ms,
			    });
			    win_s > 0.0)
				tx.log_window(win_s);
			continue;
		}
		if (replaced)
		{
			++stats.win_dropped_post;
			++stats.dropped_post_total;
			if (const double win_s = stats.record_event({
			            .status = "dropped_post",
			            .cur = replaced->cur,
			            .prev = replaced->prev,
			            .capture_ms = replaced->capture_ms,
			            .interval_ms = replaced->interval_ms,
			            .publish_ms = replaced->publish_ms,
			            .queue_ms = replaced->queue_ms,
			            .copy_ms = replaced->copy_ms,
			            .has_stereo = true,
			            .stereo_ms = replaced->stereo_ms,
			    });
			    win_s > 0.0)
				tx.log_window(win_s);
		}
		post_cv.notify_one();
	}
}
} // namespace wivrn::flow
