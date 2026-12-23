// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <openxr/openxr.h>

namespace scenes
{
// All times in OpenXR nanoseconds. predictedDisplayPeriod may already
// include the divider, so use the physical panel clock for AppSW.
struct half_rate_latch
{
	XrDuration panel_period = 0;
	XrDuration lead = 0;

	// Quest 3 AppSW needs more lead than rotational timewarp, even with a
	// very cheap render pass. Reserve one panel interval plus 12 ms for
	// Phase Sync, then apply the adaptive margin to the larger budget.
	XrDuration minimum_lead(XrDuration render_budget, XrDuration extra_safety) const
	{
		return std::max(render_budget, panel_period + 12'000'000) + extra_safety;
	}

	bool skipped(XrDuration step) const
	{
		return step > 2 * panel_period + panel_period / 2;
	}

	// Approach the new phase gradually so the server's feedback-driven
	// pacer can follow without jumping to a neighbouring video frame.
	XrTime wake_up(XrTime last_display, XrTime now, XrDuration budget)
	{
		lead = std::max(budget, lead - 250'000);
		const XrTime wake = last_display + 2 * panel_period - lead;
		// Never chase a missed slot or wait an extra period to realign.
		return wake > now and wake - now <= 2 * panel_period ? wake : 0;
	}
};
} // namespace scenes
