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

#include <chrono>
#include <cstring>

#ifdef __ANDROID__
#include <pthread.h>
#endif

namespace wivrn
{

spacewarp_flow_receiver::spacewarp_flow_receiver()
{
	worker = std::thread([this] { worker_main(); });
}

spacewarp_flow_receiver::~spacewarp_flow_receiver()
{
	{
		std::lock_guard lock(queue_mutex);
		stopping = true;
	}
	queue_cv.notify_all();
	if (worker.joinable())
		worker.join();
}

void spacewarp_flow_receiver::push_shard(shard_t && shard)
{
	++counters.shards;
	if (shard.total_shards == 0 or shard.total_shards > shard_t::max_shards or shard.shard_idx >= shard.total_shards or
	    (shard.shard_idx == 0) != shard.header.has_value())
	{
		++counters.shards_invalid;
		return;
	}

	std::optional<job> complete;
	{
		std::lock_guard lock(assembly_mutex);
		// Old frames are useless: the headset only uses the frame it is about to display
		if (newest_seen > shard.frame_idx + 3 and newest_seen < shard.frame_idx + 1024)
			return;
		newest_seen = std::max(newest_seen, shard.frame_idx);
		if (shard.frame_idx + 1024 < newest_seen)
			newest_seen = shard.frame_idx; // stream restarted

		assembly_slot * slot = nullptr;
		for (auto & s: slots)
			if (s.used and s.frame_idx == shard.frame_idx)
				slot = &s;
		if (not slot)
		{
			// Free slot, or evict the oldest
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
			return; // duplicate
		dst = std::move(shard);
		if (++slot->received == slot->shards.size())
		{
			complete = job{.frame_idx = slot->frame_idx, .shards = std::move(slot->shards)};
			slot->used = false;
			slot->shards.clear();
		}
	}

	if (complete)
	{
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
		}
		decode(j);
	}
}

void spacewarp_flow_receiver::decode(job & j)
{
	const auto t0 = std::chrono::steady_clock::now();
	const auto & h = *j.shards[0]->header;
	const size_t expected = size_t(h.width) * h.height * 2 * 2;
	if (h.width == 0 or h.height == 0 or h.uncompressed_size != expected or h.luma_width == 0 or h.luma_height == 0)
	{
		++counters.frames_failed;
		return;
	}

	compressed.clear();
	for (const auto & s: j.shards)
		compressed.insert(compressed.end(), s->payload.begin(), s->payload.end());

	auto frame = std::make_shared<decoded_flow_frame>();
	frame->frame_idx = j.frame_idx;
	frame->prev_frame_idx = h.prev_frame_idx;
	frame->width = h.width;
	frame->height = h.height;
	frame->luma_width = h.luma_width;
	frame->luma_height = h.luma_height;
	frame->ndc_step = h.ndc_step;
	if (not codec.decode(compressed, h.compression, expected, frame->data))
	{
		++counters.frames_failed;
		return;
	}

	{
		std::lock_guard lock(ring_mutex);
		ring[ring_pos] = std::move(frame);
		ring_pos = (ring_pos + 1) % ring.size();
	}
	++counters.frames_decoded;
	counters.decode_time_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
}

std::shared_ptr<const decoded_flow_frame> spacewarp_flow_receiver::lookup(uint64_t frame_idx) const
{
	std::lock_guard lock(ring_mutex);
	for (const auto & f: ring)
		if (f and f->frame_idx == frame_idx)
			return f;
	return nullptr;
}

spacewarp_flow_receiver::stats spacewarp_flow_receiver::get_stats() const
{
	return {
	        .shards = counters.shards,
	        .shards_invalid = counters.shards_invalid,
	        .frames_decoded = counters.frames_decoded,
	        .frames_failed = counters.frames_failed,
	        .frames_evicted = counters.frames_evicted,
	        .frames_dropped = counters.frames_dropped,
	        .decode_time_ns = counters.decode_time_ns,
	};
}

} // namespace wivrn
