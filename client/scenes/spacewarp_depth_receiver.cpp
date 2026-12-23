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

#include "spacewarp_depth_receiver.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <spdlog/spdlog.h>

#ifdef __linux__
#include <pthread.h>
#endif

namespace wivrn
{

namespace
{
int64_t steady_now_ns()
{
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void bump(std::atomic<uint64_t> & counter)
{
	counter.fetch_add(1, std::memory_order_relaxed);
}
} // namespace

spacewarp_depth_receiver::spacewarp_depth_receiver(threading mode) :
        mode(mode)
{
	if (mode == threading::worker)
	{
		worker = std::thread([this]() { worker_main(); });
#ifdef __linux__
		pthread_setname_np(worker.native_handle(), "depth_decoder");
#endif
	}
}

spacewarp_depth_receiver::~spacewarp_depth_receiver()
{
	{
		std::lock_guard lock(queue_mutex);
		stopping = true;
	}
	queue_cv.notify_all();
	idle_cv.notify_all();
	if (worker.joinable())
		worker.join();
}

spacewarp_depth_receiver::header_kind spacewarp_depth_receiver::classify_header(const shard_t & shard0)
{
	if (not shard0.header)
		return header_kind::invalid;

	const auto & h = *shard0.header;

	// Discontinuity-only marker: single shard, no payload
	if (h.uncompressed_size == 0)
	{
		if (shard0.total_shards == 1 and
		    shard0.shard_idx == 0 and
		    (h.flags & spacewarp_flag_discontinuity) and
		    shard0.payload.empty())
			return header_kind::discontinuity_only;
		return header_kind::invalid;
	}

	if (h.width < spacewarp_min_depth_dim or h.width > spacewarp_max_depth_dim or
	    h.height < spacewarp_min_depth_dim or h.height > spacewarp_max_depth_dim)
		return header_kind::invalid;

	if (h.precision_bits < spacewarp_min_precision_bits or h.precision_bits > spacewarp_max_precision_bits)
		return header_kind::invalid;

	if (h.uncompressed_size != 4u * uint32_t(h.width) * uint32_t(h.height))
		return header_kind::invalid;

	for (size_t v = 0; v < 2; ++v)
	{
		if (not std::isfinite(h.near_z[v]) or not std::isfinite(h.far_z[v]) or
		    h.near_z[v] <= 0.0f or h.far_z[v] <= h.near_z[v])
			return header_kind::invalid;
	}

	switch (h.depth_format)
	{
		case spacewarp_depth_format::d16_unorm_standard:
		case spacewarp_depth_format::d16_log_depth:
			break;
		default:
			return header_kind::invalid;
	}

	if (not spacewarp_compression_supported(h.compression))
		return header_kind::invalid;

	auto is_pose_valid = [](const XrPosef & p) {
		if (not std::isfinite(p.orientation.x) or
		    not std::isfinite(p.orientation.y) or
		    not std::isfinite(p.orientation.z) or
		    not std::isfinite(p.orientation.w) or
		    not std::isfinite(p.position.x) or
		    not std::isfinite(p.position.y) or
		    not std::isfinite(p.position.z))
			return false;
		const float q_len2 =
		        p.orientation.x * p.orientation.x +
		        p.orientation.y * p.orientation.y +
		        p.orientation.z * p.orientation.z +
		        p.orientation.w * p.orientation.w;
		return q_len2 >= 0.25f and q_len2 <= 4.0f;
	};

	if (h.app_delta)
	{
		const auto & d = *h.app_delta;
		if (d.prev_frame_idx == shard0.frame_idx or not is_pose_valid(d.pose))
			return header_kind::invalid;
	}

	for (const auto & hand: h.hands)
	{
		if (hand and not is_pose_valid(*hand))
			return header_kind::invalid;
	}

	if (h.overlays.size() > shard_t::max_overlays)
		return header_kind::invalid;

	for (const auto & o: h.overlays)
	{
		if (not is_pose_valid(o.pose))
			return header_kind::invalid;
		if (not std::isfinite(o.params[0]) or not std::isfinite(o.params[1]) or not std::isfinite(o.params[2]))
			return header_kind::invalid;
		switch (o.kind)
		{
			case shard_t::overlay_t::kind_t::quad:
				if (o.params[0] <= 0.0f or o.params[1] <= 0.0f)
					return header_kind::invalid;
				break;
			case shard_t::overlay_t::kind_t::cylinder:
				if (o.params[0] <= 0.0f or o.params[1] <= 0.0f or o.params[1] > 2.0f * 3.14159265f + 1e-3f or o.params[2] <= 0.0f)
					return header_kind::invalid;
				break;
			default:
				return header_kind::invalid;
		}
	}

	if (h.residual_mv)
	{
		const auto & mv = *h.residual_mv;
		size_t expected_samples = 0;
		if (not spacewarp_validate_mv_bboxes(mv.bbox, mv.width, mv.height, expected_samples) or
		    expected_samples == 0 or
		    mv.uncompressed_size != expected_samples * sizeof(int16_t) or
		    mv.compressed_size == 0 or
		    not std::isfinite(mv.max_abs_ndc) or mv.max_abs_ndc <= 0.0f or mv.max_abs_ndc > 16.0f)
			return header_kind::invalid;
	}

	return header_kind::normal;
}

bool spacewarp_depth_receiver::is_finished(uint64_t frame_idx) const
{
	return std::ranges::any_of(finished_frames, [frame_idx](const auto & f) { return f and *f == frame_idx; });
}

void spacewarp_depth_receiver::mark_finished(uint64_t frame_idx)
{
	finished_frames[finished_pos] = frame_idx;
	finished_pos = (finished_pos + 1) % finished_frames.size();
}

void spacewarp_depth_receiver::clear_slot(assembly_slot & slot)
{
	slot.used = false;
	slot.frame_idx = 0;
	slot.total_shards = 0;
	slot.received_count = 0;
	slot.shards.clear(); // keeps capacity
}

void spacewarp_depth_receiver::reset_assembly_locked()
{
	for (auto & slot: slots)
		clear_slot(slot);
	newest_seen.reset();
	finished_frames.fill(std::nullopt);
	finished_pos = 0;
}

spacewarp_depth_receiver::assembly_slot * spacewarp_depth_receiver::find_or_allocate_slot(uint64_t frame_idx, uint16_t total_shards)
{
	for (auto & slot: slots)
	{
		if (slot.used and slot.frame_idx == frame_idx)
			return &slot;
	}

	assembly_slot * target = nullptr;
	for (auto & slot: slots)
	{
		if (not slot.used)
		{
			target = &slot;
			break;
		}
	}

	if (not target)
	{
		// Evict the oldest incomplete frame, but never in favour of an even older one
		target = &*std::ranges::min_element(slots, {}, &assembly_slot::frame_idx);
		if (target->frame_idx > frame_idx)
			return nullptr;
		bump(counters.frames_evicted_incomplete);
		clear_slot(*target);
	}

	target->used = true;
	target->frame_idx = frame_idx;
	target->total_shards = total_shards;
	target->received_count = 0;
	target->shards.clear();
	target->shards.resize(total_shards);
	return target;
}

void spacewarp_depth_receiver::push_shard(shard_t && shard)
{
	bump(counters.shards_received);

	// Per-shard consistency
	if (shard.total_shards == 0 or
	    shard.total_shards > shard_t::max_shards or
	    shard.shard_idx >= shard.total_shards)
	{
		bump(counters.shards_invalid);
		return;
	}

	std::optional<decode_job> job;
	std::shared_ptr<decoded_depth_frame> marker;

	{
		std::lock_guard lock(assembly_mutex);

		const uint64_t frame_idx = shard.frame_idx;

		if (newest_seen and frame_idx + reset_backward_jump < *newest_seen)
		{
			spdlog::info("SpaceWarp depth: frame index jumped back from {} to {}, resetting receiver", *newest_seen, frame_idx);
			reset_assembly_locked();
			std::lock_guard ring_lock(ring_mutex);
			ring.fill(nullptr);
		}

		if (newest_seen and frame_idx + max_frame_age < *newest_seen)
		{
			bump(counters.shards_stale);
			return;
		}

		if (is_finished(frame_idx))
		{
			// Late duplicate of a frame already completed or rejected
			bump(counters.shards_duplicate);
			return;
		}

		if (not newest_seen or frame_idx > *newest_seen)
		{
			newest_seen = frame_idx;
			// Abandon incomplete frames that are now too old
			for (auto & slot: slots)
			{
				if (slot.used and slot.frame_idx + max_frame_age < frame_idx)
				{
					bump(counters.frames_evicted_incomplete);
					clear_slot(slot);
				}
			}
		}

		assembly_slot * slot = find_or_allocate_slot(frame_idx, shard.total_shards);
		if (not slot)
		{
			bump(counters.shards_stale);
			return;
		}

		if (shard.total_shards != slot->total_shards)
		{
			bump(counters.shards_invalid);
			return;
		}

		// Duplicate UDP guard, before counting the shard
		if (slot->shards[shard.shard_idx])
		{
			bump(counters.shards_duplicate);
			return;
		}

		if (shard.shard_idx == 0)
		{
			switch (classify_header(shard))
			{
				case header_kind::invalid:
					bump(counters.shards_invalid);
					bump(counters.frames_rejected);
					mark_finished(frame_idx);
					clear_slot(*slot);
					return;

				case header_kind::discontinuity_only: {
					const auto & h = *shard.header;
					marker = std::make_shared<decoded_depth_frame>();
					marker->frame_idx = frame_idx;
					marker->near_z = h.near_z;
					marker->far_z = h.far_z;
					marker->depth_format = h.depth_format;
					marker->precision_bits = h.precision_bits;
					marker->flags = h.flags;
					marker->valid = false;
					marker->app_delta.reset();
					marker->hands = {};
					marker->overlays.clear();
					marker->has_residual_mv = false;
					marker->mv_pixels.clear();
					mark_finished(frame_idx);
					clear_slot(*slot);
					break;
				}

				case header_kind::normal:
					break;
			}
		}

		last_rx_ns.store(steady_now_ns(), std::memory_order_relaxed);

		if (not marker)
		{
			slot->shards[shard.shard_idx] = std::move(shard);
			++slot->received_count;

			if (slot->received_count == slot->total_shards and slot->shards[0] and slot->shards[0]->header)
			{
				job.emplace();
				job->frame_idx = frame_idx;
				job->header = *slot->shards[0]->header;
				job->shards = std::move(slot->shards);
				mark_finished(frame_idx);
				clear_slot(*slot);
				bump(counters.frames_completed);
			}
		}
	}

	if (marker)
	{
		bump(counters.frames_discontinuity);
		publish(std::move(marker));
		return;
	}

	if (job)
		enqueue(std::move(*job));
}

void spacewarp_depth_receiver::enqueue(decode_job && job)
{
	if (mode == threading::inline_decode)
	{
		std::lock_guard lock(decode_mutex);
		decode(job);
		return;
	}

	{
		std::lock_guard lock(queue_mutex);
		while (queue.size() >= max_pending_decodes)
		{
			queue.pop_front();
			bump(counters.frames_dropped_queue);
		}
		queue.push_back(std::move(job));
	}
	queue_cv.notify_one();
}

void spacewarp_depth_receiver::worker_main()
{
	while (true)
	{
		decode_job job;
		{
			std::unique_lock lock(queue_mutex);
			queue_cv.wait(lock, [this]() { return stopping or not queue.empty(); });
			if (stopping)
				return;
			job = std::move(queue.front());
			queue.pop_front();
			busy = true;
		}

		try
		{
			std::lock_guard lock(decode_mutex);
			decode(job);
		}
		catch (std::exception & e)
		{
			bump(counters.frames_decode_failed);
			spdlog::warn("SpaceWarp depth: decode of frame {} failed: {}", job.frame_idx, e.what());
		}

		// Release the shard buffers before reporting idle
		job.shards.clear();

		{
			std::lock_guard lock(queue_mutex);
			busy = false;
		}
		idle_cv.notify_all();
	}
}

std::shared_ptr<decoded_depth_frame> spacewarp_depth_receiver::acquire_pool_frame()
{
	// A pooled frame is free when nobody but the pool references it
	for (auto & entry: pool)
	{
		if (not entry)
		{
			entry = std::make_shared<decoded_depth_frame>();
			return entry;
		}
		if (entry.use_count() == 1)
			return entry;
	}
	// Every pooled frame is still in use (render thread holding several), allocate a temporary one
	return std::make_shared<decoded_depth_frame>();
}

void spacewarp_depth_receiver::decode(decode_job & job)
{
	const auto & h = job.header;

	std::span<const uint8_t> compressed;
	if (job.shards.size() == 1)
	{
		compressed = job.shards[0]->payload;
	}
	else
	{
		size_t total = 0;
		for (const auto & s: job.shards)
			total += s->payload.size();
		compressed_scratch.resize(total);
		size_t offset = 0;
		for (const auto & s: job.shards)
		{
			if (not s->payload.empty())
				std::memcpy(compressed_scratch.data() + offset, s->payload.data(), s->payload.size());
			offset += s->payload.size();
		}
		compressed = compressed_scratch;
	}

	std::span<const uint8_t> depth_compressed = compressed;
	std::span<const uint8_t> mv_compressed{};
	if (h.residual_mv)
	{
		if (h.residual_mv->compressed_size >= compressed.size())
		{
			bump(counters.frames_decode_failed);
			spdlog::warn("SpaceWarp depth: frame {} residual_mv compressed_size {} >= payload {}",
			             job.frame_idx,
			             h.residual_mv->compressed_size,
			             compressed.size());
			return;
		}
		const size_t depth_bytes = compressed.size() - h.residual_mv->compressed_size;
		depth_compressed = compressed.subspan(0, depth_bytes);
		mv_compressed = compressed.subspan(depth_bytes, h.residual_mv->compressed_size);
	}

	auto frame = acquire_pool_frame();
	const int64_t decode_start_ns = steady_now_ns();
	if (not spacewarp_decode_depth(
	            codec,
	            depth_compressed,
	            h.uncompressed_size,
	            h.width,
	            h.height,
	            h.precision_bits,
	            h.compression,
	            /*expand_to_unorm16=*/true,
	            frame->pixels))
	{
		bump(counters.frames_decode_failed);
		spdlog::warn("SpaceWarp depth: failed to decode frame {} ({}x{}, {} B compressed)", job.frame_idx, h.width, h.height, depth_compressed.size());
		return;
	}

	frame->has_residual_mv = false;
	frame->mv_width = 0;
	frame->mv_height = 0;
	frame->mv_bbox = {};
	frame->mv_max_abs_ndc = 2.0f;
	frame->mv_pixels.clear();
	if (h.residual_mv and not mv_compressed.empty())
	{
		const auto & mv = *h.residual_mv;
		if (spacewarp_decode_residual_mv(codec, mv_compressed, mv.uncompressed_size, h.compression, frame->mv_pixels) and
		    frame->mv_pixels.size() * sizeof(int16_t) == mv.uncompressed_size)
		{
			frame->has_residual_mv = true;
			frame->mv_width = mv.width;
			frame->mv_height = mv.height;
			frame->mv_bbox = mv.bbox;
			frame->mv_max_abs_ndc = mv.max_abs_ndc;
		}
		else
		{
			frame->mv_pixels.clear();
			spdlog::warn("SpaceWarp depth: frame {} residual MV decode failed ({} B), falling back to static depth MV",
			             job.frame_idx,
			             mv_compressed.size());
		}
	}
	const int64_t decode_elapsed_ns = steady_now_ns() - decode_start_ns;

	frame->frame_idx = job.frame_idx;
	frame->width = h.width;
	frame->height = h.height;
	frame->near_z = h.near_z;
	frame->far_z = h.far_z;
	frame->depth_format = h.depth_format;
	frame->precision_bits = h.precision_bits;
	frame->flags = frame->has_residual_mv ? h.flags : uint8_t(h.flags & ~spacewarp_mv_flags);
	frame->valid = true;
	frame->app_delta = h.app_delta;
	frame->hands = h.hands;
	frame->overlays = h.overlays;

	bump(counters.frames_decoded);
	if (decode_elapsed_ns > 0)
		counters.decode_time_ns.fetch_add(static_cast<uint64_t>(decode_elapsed_ns), std::memory_order_relaxed);
	publish(std::move(frame));
}

void spacewarp_depth_receiver::publish(std::shared_ptr<decoded_depth_frame> frame)
{
	std::lock_guard lock(ring_mutex);
	auto & entry = ring[frame->frame_idx % decoded_ring_size];
	if (entry and entry->frame_idx > frame->frame_idx)
		return; // a newer frame already took this slot
	frame->ready_at = std::chrono::steady_clock::now();
	entry = std::move(frame);
}

std::shared_ptr<const decoded_depth_frame> spacewarp_depth_receiver::lookup(uint64_t frame_idx) const
{
	std::lock_guard lock(ring_mutex);
	const auto & entry = ring[frame_idx % decoded_ring_size];
	if (entry and entry->frame_idx == frame_idx)
		return entry;
	return nullptr;
}

bool spacewarp_depth_receiver::active(std::chrono::steady_clock::duration timeout) const
{
	const int64_t last = last_rx_ns.load(std::memory_order_relaxed);
	if (last == 0)
		return false;
	return steady_now_ns() - last <= std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count();
}

spacewarp_depth_receiver::stats spacewarp_depth_receiver::get_stats() const
{
	auto r = [](const std::atomic<uint64_t> & c) { return c.load(std::memory_order_relaxed); };
	return stats{
	        .shards_received = r(counters.shards_received),
	        .shards_duplicate = r(counters.shards_duplicate),
	        .shards_invalid = r(counters.shards_invalid),
	        .shards_stale = r(counters.shards_stale),
	        .frames_completed = r(counters.frames_completed),
	        .frames_decoded = r(counters.frames_decoded),
	        .frames_discontinuity = r(counters.frames_discontinuity),
	        .frames_rejected = r(counters.frames_rejected),
	        .frames_decode_failed = r(counters.frames_decode_failed),
	        .frames_evicted_incomplete = r(counters.frames_evicted_incomplete),
	        .frames_dropped_queue = r(counters.frames_dropped_queue),
	        .decode_time_ns = r(counters.decode_time_ns),
	};
}

void spacewarp_depth_receiver::reset()
{
	{
		std::lock_guard lock(assembly_mutex);
		reset_assembly_locked();
	}
	{
		std::lock_guard lock(queue_mutex);
		queue.clear();
	}
	flush();
	{
		std::lock_guard lock(ring_mutex);
		ring.fill(nullptr);
	}
	last_rx_ns.store(0, std::memory_order_relaxed);
}

void spacewarp_depth_receiver::flush()
{
	if (mode == threading::inline_decode)
		return;
	std::unique_lock lock(queue_mutex);
	idle_cv.wait(lock, [this]() { return stopping or (queue.empty() and not busy); });
}

} // namespace wivrn
