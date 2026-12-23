// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <utility>

namespace wivrn::flow
{
// Single compositor producer and one reader. Call under the capture mutex.
// Only replace whole pending pairs. A skipped inference must not skip RGB history.
class rgb_history
{
public:
	struct pair
	{
		int previous = -1;
		int current = -1;
		bool contains(int i) const
		{
			return i == previous || i == current;
		}
	};
	// Up to two being copied, two pending, one being recorded.
	static constexpr int capacity = 5;

	int writable() const
	{
		for (int i = 0; i < capacity; ++i)
			if (i != last && !pending.contains(i) && !reading.contains(i))
				return i;
		return -1;
	}

	bool publish(int slot)
	{
		const bool replaced = available();
		pending = {last, slot};
		last = slot;
		return replaced;
	}

	bool available() const
	{
		return pending.previous >= 0;
	}

	pair take()
	{
		reading = std::exchange(pending, {});
		return reading;
	}

	void release()
	{
		reading = {};
	}

	void reset()
	{
		last = -1;
		pending = {};
		// The worker may still be copying the previous epoch.
	}

private:
	int last = -1;
	pair pending, reading;
};

// Triple-buffered latest-only handoff from the inference thread to the
// post-processing thread. Call all methods under the post mutex.
class post_mailbox
{
public:
	static constexpr int capacity = 3;

	struct publish_result
	{
		int next_writer = -1;
		bool replaced = false;
		int replaced_slot = -1;
	};

	int initial_writer() const
	{
		return 0;
	}

	publish_result publish(int writer)
	{
		const int old_pending = pending;
		pending = writer;
		int next = -1;
		if (old_pending >= 0 && old_pending != pending && old_pending != processing)
		{
			next = old_pending;
		}
		else
		{
			for (int i = 0; i < capacity; ++i)
			{
				if (i != pending && i != processing)
				{
					next = i;
					break;
				}
			}
		}
		return {next, old_pending >= 0, old_pending};
	}

	bool available() const
	{
		return pending >= 0;
	}

	int take()
	{
		processing = std::exchange(pending, -1);
		return processing;
	}

	void release()
	{
		processing = -1;
	}

	int reset()
	{
		return std::exchange(pending, -1);
	}

private:
	int pending = -1;
	int processing = -1;
};
} // namespace wivrn::flow
