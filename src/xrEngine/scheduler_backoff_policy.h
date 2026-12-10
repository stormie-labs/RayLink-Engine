#pragma once

#include <cstdint>

namespace scheduler_backoff
{
constexpr std::uint32_t kSlowCallbackThresholdUs = 3000;
constexpr std::uint8_t kRequiredSlowSamples = 2;

struct State
{
	std::uint8_t consecutive_slow = 0;
	std::uint32_t backoff_interval_ms = 0;
};

inline std::uint32_t adjust_interval(State& state, bool enabled, std::uint32_t actual_cost_us,
	std::uint32_t selected_interval_ms, std::uint32_t min_interval_ms, std::uint32_t max_interval_ms)
{
	if (!enabled || actual_cost_us < kSlowCallbackThresholdUs || max_interval_ms <= min_interval_ms)
	{
		state = {};
		return selected_interval_ms;
	}

	if (state.consecutive_slow < kRequiredSlowSamples)
		++state.consecutive_slow;

	const std::uint32_t current_interval = state.backoff_interval_ms > selected_interval_ms
		? state.backoff_interval_ms : selected_interval_ms;
	if (state.consecutive_slow < kRequiredSlowSamples || current_interval >= max_interval_ms)
	{
		state.backoff_interval_ms = current_interval > max_interval_ms ? max_interval_ms : current_interval;
		return state.backoff_interval_ms;
	}

	const std::uint32_t remaining_interval = max_interval_ms - current_interval;
	const std::uint32_t increase = remaining_interval / 4u + (remaining_interval % 4u != 0);
	state.backoff_interval_ms = current_interval + increase;
	return state.backoff_interval_ms;
}
}
