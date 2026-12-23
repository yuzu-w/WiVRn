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

#include "spacewarp_flow_receiver.h"

#include <algorithm>
#include <cmath>
#include <limits>

#ifdef __ANDROID__
#include <pthread.h>
#endif

namespace wivrn
{

spacewarp_flow_receiver::spacewarp_flow_receiver(threading mode) :
        mode_(mode)
{
	if (mode_ == threading::worker)
		worker = std::thread([this] { worker_main(); });
}

spacewarp_flow_receiver::~spacewarp_flow_receiver()
{
	if (mode_ == threading::worker)
	{
		{
			std::lock_guard lock(queue_mutex);
			stopping = true;
		}
		queue_cv.notify_all();
		if (worker.joinable())
			worker.join();
	}
}

void spacewarp_flow_receiver::push_shard(shard_t && shard)
{
	++counters.shards_received;
	if (shard.total_shards == 0 or shard.total_shards > shard_t::max_shards or
	    shard.shard_idx >= shard.total_shards or
	    (shard.shard_idx == 0) != shard.header.has_value())
	{
		++counters.shards_invalid;
		return;
	}

	last_shard_ns_.store(
	        std::chrono::duration_cast<std::chrono::nanoseconds>(
	                std::chrono::steady_clock::now().time_since_epoch())
	                .count(),
	        std::memory_order_relaxed);

	std::optional<job> complete;
	{
		std::lock_guard lock(assembly_mutex);
		if (shard.frame_idx + reset_backward_jump < newest_seen)
		{
			// Stream restarted: discard partial shards from the old timeline.
			for (auto & s: slots)
			{
				s.used = false;
				s.shards.clear();
			}
			newest_seen = shard.frame_idx;
		}
		else if (newest_seen > shard.frame_idx + max_frame_age)
		{
			++counters.shards_stale;
			return;
		}
		else
		{
			newest_seen = std::max(newest_seen, shard.frame_idx);
		}

		assembly_slot * slot = nullptr;
		for (auto & s: slots)
			if (s.used and s.frame_idx == shard.frame_idx)
				slot = &s;
		if (not slot)
		{
			for (auto & s: slots)
				if (not s.used)
				{
					slot = &s;
					break;
				}
			if (not slot)
			{
				slot = &slots[0];
				for (auto & s: slots)
					if (s.frame_idx < slot->frame_idx)
						slot = &s;
				++counters.frames_evicted;
			}
			slot->used = true;
			slot->frame_idx = shard.frame_idx;
			slot->received = 0;
			slot->shards.assign(shard.total_shards, std::nullopt);
		}
		if (slot->shards.size() != shard.total_shards)
		{
			++counters.shards_invalid;
			return;
		}
		auto & dst = slot->shards[shard.shard_idx];
		if (dst)
		{
			++counters.shards_duplicate;
			return;
		}
		dst = std::move(shard);
		if (++slot->received == slot->shards.size())
		{
			complete = job{
			        .frame_idx = slot->frame_idx,
			        .gen = reset_gen_.load(std::memory_order_acquire),
			        .shards = std::move(slot->shards),
			};
			slot->used = false;
			slot->shards.clear();
		}
	}

	if (complete)
	{
		if (mode_ == threading::inline_decode)
		{
			decode(*complete);
			return;
		}
		{
			std::lock_guard lock(queue_mutex);
			if (queue.size() >= max_pending)
			{
				queue.pop_front();
				++counters.frames_dropped;
			}
			queue.push_back(std::move(*complete));
		}
		queue_cv.notify_one();
	}
}

void spacewarp_flow_receiver::worker_main()
{
#ifdef __ANDROID__
	pthread_setname_np(pthread_self(), "flow_decode");
#endif
	while (true)
	{
		job j;
		{
			std::unique_lock lock(queue_mutex);
			queue_cv.wait(lock, [&] { return stopping or not queue.empty(); });
			if (stopping)
				return;
			j = std::move(queue.front());
			queue.pop_front();
			active_decode = true;
		}
		decode(j);
		{
			std::lock_guard lock(queue_mutex);
			active_decode = false;
			if (queue.empty())
				idle_cv.notify_all();
		}
	}
}

void spacewarp_flow_receiver::record_late_locked(const decoded_flow_frame & frame,
                                                 uint64_t expected_prev_frame_idx,
                                                 std::chrono::steady_clock::time_point query_time)
{
	if (frame.prev_frame_idx == expected_prev_frame_idx)
		++counters.frames_late_match;
	else
		++counters.frames_late_mismatch;
	const int64_t us = std::max<int64_t>(
	        0,
	        std::chrono::duration_cast<std::chrono::microseconds>(frame.ready_at - query_time).count());
	if (late_samples_us.size() < max_late_samples)
		late_samples_us.push_back(static_cast<uint32_t>(std::min<int64_t>(us, std::numeric_limits<uint32_t>::max())));
}

void spacewarp_flow_receiver::decode(job & j)
{
	if (j.gen != reset_gen_.load(std::memory_order_acquire))
		return;
	const auto t0 = std::chrono::steady_clock::now();
	const auto & h = *j.shards[0]->header;
	const uint64_t expected64 = uint64_t(h.width) * h.height * 2u * 2u;
	if (h.width == 0 or h.height == 0 or
	    h.width > shard_t::max_dim or h.height > shard_t::max_dim or
	    h.luma_width == 0 or h.luma_width > 4096 or
	    h.luma_height == 0 or h.luma_height > 4096 or
	    expected64 > spacewarp_flow_max_uncompressed_size or
	    h.uncompressed_size != uint32_t(expected64) or
	    not std::isfinite(h.ndc_step[0]) or h.ndc_step[0] <= 0.f or
	    not std::isfinite(h.ndc_step[1]) or h.ndc_step[1] <= 0.f)
	{
		++counters.frames_failed;
		return;
	}

	constexpr size_t max_compressed_bytes = spacewarp_flow_max_uncompressed_size + 1024u;
	compressed.clear();
	for (const auto & s: j.shards)
	{
		if (compressed.size() + s->payload.size() > max_compressed_bytes)
		{
			++counters.frames_failed;
			return;
		}
		compressed.insert(compressed.end(), s->payload.begin(), s->payload.end());
	}
	if (compressed.empty())
	{
		++counters.frames_failed;
		return;
	}

	auto frame = std::make_shared<decoded_flow_frame>();
	frame->frame_idx = j.frame_idx;
	frame->prev_frame_idx = h.prev_frame_idx;
	frame->width = h.width;
	frame->height = h.height;
	frame->luma_width = h.luma_width;
	frame->luma_height = h.luma_height;
	frame->ndc_step = h.ndc_step;
	frame->compressed_bytes = static_cast<uint32_t>(compressed.size());
	if (not codec.decode(compressed, h.compression, size_t(expected64), frame->data))
	{
		++counters.frames_failed;
		return;
	}

	const auto ready_at = std::chrono::steady_clock::now();
	frame->ready_at = ready_at;
	const uint32_t wire_bytes = frame->compressed_bytes;

	{
		std::lock_guard lock(ring_mutex);
		if (j.gen != reset_gen_.load(std::memory_order_acquire))
			return;
		for (auto & m: missed)
		{
			if (m.used and m.frame_idx == frame->frame_idx)
			{
				record_late_locked(*frame, m.expected_prev_frame_idx, m.query_time);
				m.used = false;
			}
		}
		ring[ring_pos] = std::move(frame);
		ring_pos = (ring_pos + 1) % ring.size();
	}
	++counters.frames_decoded;
	counters.compressed_bytes += wire_bytes;
	counters.decode_time_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(ready_at - t0).count();
}

std::shared_ptr<const decoded_flow_frame> spacewarp_flow_receiver::lookup(uint64_t frame_idx) const
{
	std::lock_guard lock(ring_mutex);
	for (const auto & f: ring)
		if (f and f->frame_idx == frame_idx)
			return f;
	return nullptr;
}

void spacewarp_flow_receiver::record_missed_query(uint64_t frame_idx,
                                                  uint64_t expected_prev_frame_idx,
                                                  std::chrono::steady_clock::time_point query_time)
{
	std::lock_guard lock(ring_mutex);
	// Handle the narrow window where decode() published right after lookup() returned null.
	for (const auto & f: ring)
	{
		if (f and f->frame_idx == frame_idx)
		{
			record_late_locked(*f, expected_prev_frame_idx, query_time);
			return;
		}
	}
	for (auto & m: missed)
	{
		if (m.used and m.frame_idx == frame_idx)
		{
			m.expected_prev_frame_idx = expected_prev_frame_idx;
			m.query_time = query_time;
			return;
		}
	}
	missed[missed_pos] = {
	        .used = true,
	        .frame_idx = frame_idx,
	        .expected_prev_frame_idx = expected_prev_frame_idx,
	        .query_time = query_time,
	};
	missed_pos = (missed_pos + 1) % missed.size();
}

std::vector<uint32_t> spacewarp_flow_receiver::take_late_samples()
{
	std::lock_guard lock(ring_mutex);
	std::vector<uint32_t> out;
	out.swap(late_samples_us);
	return out;
}

bool spacewarp_flow_receiver::active(std::chrono::steady_clock::duration timeout) const
{
	const int64_t last = last_shard_ns_.load(std::memory_order_relaxed);
	if (last == 0)
		return false;
	const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
	                            std::chrono::steady_clock::now().time_since_epoch())
	                            .count();
	return now - last <= std::chrono::duration_cast<std::chrono::nanoseconds>(timeout).count();
}

spacewarp_flow_receiver::stats spacewarp_flow_receiver::get_stats() const
{
	return {
	        .shards_received = counters.shards_received,
	        .shards_duplicate = counters.shards_duplicate,
	        .shards_invalid = counters.shards_invalid,
	        .shards_stale = counters.shards_stale,
	        .frames_decoded = counters.frames_decoded,
	        .frames_failed = counters.frames_failed,
	        .frames_evicted = counters.frames_evicted,
	        .frames_dropped = counters.frames_dropped,
	        .frames_late_match = counters.frames_late_match,
	        .frames_late_mismatch = counters.frames_late_mismatch,
	        .compressed_bytes = counters.compressed_bytes,
	        .decode_time_ns = counters.decode_time_ns,
	};
}

void spacewarp_flow_receiver::reset()
{
	reset_gen_.fetch_add(1, std::memory_order_acq_rel);
	{
		std::lock_guard lock(assembly_mutex);
		for (auto & s: slots)
		{
			s.used = false;
			s.shards.clear();
		}
		newest_seen = 0;
	}
	{
		std::lock_guard lock(queue_mutex);
		queue.clear();
	}
	{
		std::lock_guard lock(ring_mutex);
		ring = {};
		ring_pos = 0;
		missed = {};
		missed_pos = 0;
		late_samples_us.clear();
	}
}

void spacewarp_flow_receiver::flush()
{
	if (mode_ != threading::worker)
		return;
	std::unique_lock lock(queue_mutex);
	idle_cv.wait(lock, [&] { return queue.empty() and not active_decode; });
}

} // namespace wivrn
