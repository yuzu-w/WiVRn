// SPDX-License-Identifier: GPL-3.0-or-later
// g++ -std=c++23 -Iclient tests/test_half_rate_latch.cpp -o /tmp/test_half_rate_latch
#include "scenes/half_rate_latch.h"
#include <cassert>

int main()
{
	for (const int hz: {72, 80, 90, 120})
	{
		const XrDuration panel = 1'000'000'000 / hz;
		const XrTime last = 1'000'000'000;
		const XrTime next = last + 2 * panel;
		scenes::half_rate_latch latch{panel, 36'000'000};
		const XrDuration budget = latch.minimum_lead(18'000'000, 2'000'000);
		assert(budget == panel + 14'000'000);
		assert(latch.minimum_lead(30'000'000, 1'000'000) == 31'000'000);
		assert(not latch.skipped(2 * panel));
		assert(not latch.skipped(2 * panel + 500'000));
		assert(latch.skipped(3 * panel));
		assert(latch.skipped(4 * panel));

		XrTime now = last - latch.lead + 8'000'000;
		for (int i = 0; i < 80; ++i)
		{
			const XrDuration previous = latch.lead;
			const XrTime wake = latch.wake_up(last, now, budget);
			assert(wake == next - latch.lead);
			assert(latch.lead >= budget and latch.lead >= previous - 250'000);
			now = wake - 2 * panel + 8'000'000;
		}
		assert(latch.lead == budget);
		// A workload spike must increase the budget immediately.
		assert(latch.wake_up(last, now, budget + 2'000'000) == next - budget - 2'000'000);
		// Late CPU, suspended session, or prediction too far ahead.
		assert(latch.wake_up(last, next - budget, budget) == 0);
		assert(latch.wake_up(last, next + panel, budget) == 0);
		assert(latch.wake_up(last, last - 3 * panel, budget) == 0);
	}
}
