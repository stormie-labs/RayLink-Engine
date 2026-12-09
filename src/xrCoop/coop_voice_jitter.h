#pragma once

#include <cstddef>
#include <cstdint>

namespace coop
{
namespace voice_jitter
{
constexpr std::size_t kPrebufferFrames = 2;
constexpr std::uint64_t kMaxInitialWaitMs = 40;

inline bool ready(std::size_t pending_frames, bool output_active, std::uint64_t queued_at_ms, std::uint64_t now_ms) noexcept
{
	if (pending_frames == 0)
		return false;
	if (output_active || pending_frames >= kPrebufferFrames)
		return true;
	return now_ms >= queued_at_ms && now_ms - queued_at_ms >= kMaxInitialWaitMs;
}
} // namespace voice_jitter
} // namespace coop
