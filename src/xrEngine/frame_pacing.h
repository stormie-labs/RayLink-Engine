#pragma once

#include "../xrCoop/coop_frame_stats_rules.h"

#include <algorithm>
#include <cstdint>

// Frame pacing smoothing (frame_pacing_smooth, off by default): a frame that is ready early waits until a steady interval has
// passed since the previous one, so short and long frames stop alternating. The interval is a high percentile of the recent
// frames' own work (the time from the previous release to this frame's arrival, the hold excluded), so the holds never feed
// back into it. A frame longer than the interval goes on at once; a gap (a load, a hitch, a window switch) starts over; the
// smoothing never holds the game below 20 frames a second. Used by xrEngine/coop/coop_frame_pacing.cpp with the waits of
// frame_limiter.h, and by the unit-test exe (tests/test_frame_pacing.cpp).
namespace frame_pacing
{
constexpr uint32_t kSamples = 32; // the recent frames the interval is taken from
constexpr uint32_t kMinSamples = 8; // fewer: no hold
constexpr uint32_t kPercentile = 75; // this share of the recent frames is no longer than the interval
constexpr uint64_t kGapUs = 250000; // a frame this long starts over
constexpr uint64_t kMaxTargetUs = 50000; // a longer interval holds nothing

class Smoother
{
public:
	// The frame reached the pacing point at now_us: µs to hold it (0: it goes on at once). released() follows the hold.
	uint64_t arrive(uint64_t now_us)
	{
		if (!m_have_release)
			return 0;
		const uint64_t work = now_us > m_release_us ? now_us - m_release_us : 0;
		if (work >= kGapUs)
		{
			clear();
			return 0;
		}
		m_work[m_next] = uint32_t(work);
		m_next = (m_next + 1) % kSamples;
		m_count = (std::min)(m_count + 1, kSamples); // parenthesised: windows.h can define min
		if (m_count < kMinSamples)
			return 0;
		const uint64_t interval = target();
		return interval > kMaxTargetUs || work >= interval ? 0 : interval - work;
	}

	// The frame went on at now_us.
	void released(uint64_t now_us)
	{
		m_release_us = now_us;
		m_have_release = true;
	}

	// The interval: the kPercentile nearest rank of the recent work, µs; 0 without samples.
	uint64_t target() const
	{
		if (!m_count)
			return 0;
		uint32_t sorted[kSamples];
		std::copy(m_work, m_work + m_count, sorted);
		const uint32_t rank = coop::frame_stats::rank_index(kPercentile, m_count);
		std::nth_element(sorted, sorted + rank, sorted + m_count);
		return sorted[rank];
	}

	void clear()
	{
		m_count = m_next = 0;
		m_have_release = false;
	}

	uint32_t count() const { return m_count; }

private:
	uint32_t m_work[kSamples] = {};
	uint32_t m_count = 0;
	uint32_t m_next = 0;
	uint64_t m_release_us = 0;
	bool m_have_release = false;
};
} // namespace frame_pacing
