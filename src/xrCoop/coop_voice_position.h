#pragma once

#include <cstdint>

namespace coop
{
namespace voice_position
{
inline bool belongs_to_world(std::uint32_t sample_epoch, std::uint32_t sample_generation,
	std::uint32_t current_epoch, std::uint32_t current_generation) noexcept
{
	return sample_epoch == current_epoch && sample_generation == current_generation;
}

inline bool is_fresh(std::uint64_t received_age_ms, std::uint64_t maximum_age_ms) noexcept
{
	return received_age_ms <= maximum_age_ms;
}
} // namespace voice_position
} // namespace coop
