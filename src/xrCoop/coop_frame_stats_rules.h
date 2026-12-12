// Anomaly Coop — the numbers of the performance overlay (xrEngine/coop/coop_perf_overlay.cpp): a fixed ring of the latest frame
// intervals, their summary over the last kWindowUs and the overlay's lines. The definitions are those of the frame series tools
// (tests/tools/dx12_series.py): the mean frame time is the window over its frame count, "1% low" is the reciprocal mean of the
// slowest ceil(N/100) intervals, percentiles are nearest rank. A spike is an interval of kSpikeFactor medians or more.
// Fixed members, no heap: the summary sorts a scratch the caller owns, a few times a second.
// Pure C++17, header-only, no engine dependencies: used by the engine and by the unit-test exe (tests/test_frame_stats.cpp).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>

namespace coop
{
namespace frame_stats
{
constexpr uint32_t kCapacity = 2048; // intervals kept: the whole window up to ~400 frames a second
constexpr uint64_t kWindowUs = 5000000; // the summary covers the last 5 s
// A second or more without a drawn frame (a load, a minimised window, a pause of the main thread) is no frame: a new window
// starts. The freeze watcher (coop_device_stalls.h) tells such stretches in the log.
constexpr uint32_t kGapUs = 1000000;
constexpr uint64_t kRefreshUs = 250000; // the text is rewritten 4 times a second, not every frame
constexpr uint32_t kSpikeFactor = 2;
constexpr int kDetailMax = 2; // perf_overlay: 0 off, 1 one line, 2 the detailed block
constexpr uint32_t kMaxLines = 4;
constexpr uint32_t kLineSize = 64;

class Ring
{
public:
	// false: `us` is a gap, the ring is empty again and the interval is not kept
	bool push(uint32_t us)
	{
		if (us >= kGapUs)
		{
			clear();
			return false;
		}
		m_us[m_next] = us;
		m_next = (m_next + 1) % kCapacity;
		if (m_size < kCapacity)
			++m_size;
		return true;
	}

	void clear()
	{
		m_next = 0;
		m_size = 0;
	}

	uint32_t size() const { return m_size; }

	// The i-th newest interval, 0 the latest; i < size()
	uint32_t newest(uint32_t i) const { return m_us[(m_next + kCapacity - 1 - i) % kCapacity]; }

private:
	uint32_t m_us[kCapacity]{};
	uint32_t m_next = 0;
	uint32_t m_size = 0;
};

struct Summary
{
	uint32_t frames = 0; // intervals in the window
	uint64_t span_us = 0; // their sum
	uint32_t mean_us = 0;
	uint32_t p50_us = 0;
	uint32_t p99_us = 0;
	uint32_t max_us = 0;
	uint32_t low1_us = 0; // the mean of the slowest ceil(frames / 100)
	uint32_t spikes = 0;
};

inline double per_second(uint64_t frames, uint64_t us)
{
	return us ? double(frames) * 1000000.0 / double(us) : 0.0;
}

// Nearest rank of percentile `p` (1..100) among `n` sorted values: the index of the ceil(p * n / 100)-th one.
constexpr uint32_t rank_index(uint32_t p, uint32_t n)
{
	return n ? (p * n + 99) / 100 - 1 : 0;
}

// The newest intervals that fit in `window_us`, at least the latest one when there is any. `scratch` holds kCapacity values and
// is sorted in place; the ring is only read.
inline Summary summarize(const Ring& ring, uint32_t* scratch, uint64_t window_us = kWindowUs)
{
	Summary s;
	const uint32_t size = ring.size();
	while (s.frames < size)
	{
		const uint32_t us = ring.newest(s.frames);
		if (s.frames && s.span_us + us > window_us)
			break;
		scratch[s.frames++] = us;
		s.span_us += us;
	}
	if (!s.frames)
		return s;
	std::sort(scratch, scratch + s.frames);
	const uint32_t n = s.frames;
	s.mean_us = uint32_t(s.span_us / n);
	s.p50_us = scratch[rank_index(50, n)];
	s.p99_us = scratch[rank_index(99, n)];
	s.max_us = scratch[n - 1];
	const uint32_t tail = (n + 99) / 100;
	uint64_t slow = 0;
	for (uint32_t i = n - tail; i < n; ++i)
		slow += scratch[i];
	s.low1_us = uint32_t(slow / tail);
	const uint64_t spike = uint64_t(s.p50_us) * kSpikeFactor;
	// sorted: the spikes are the tail from the first value at or above the limit
	s.spikes = uint32_t(scratch + n - std::lower_bound(scratch, scratch + n, spike, [](uint32_t v, uint64_t limit) {
		return v < limit;
	}));
	if (!s.p50_us)
		s.spikes = 0; // a zero median names no spike
	return s;
}

// The first draw writes; then once every kRefreshUs, and again when the clock reads out of order.
constexpr bool refresh_due(uint64_t now_us, uint64_t last_us, bool first)
{
	return first || now_us < last_us || now_us - last_us >= kRefreshUs;
}

constexpr int detail_of(int setting)
{
	return setting < 0 ? 0 : setting > kDetailMax ? kDetailMax : setting;
}

// perf_overlay_pos
enum class Corner : int
{
	TopLeft,
	TopRight,
	BottomLeft,
	BottomRight,
};

constexpr Corner corner_of(int setting)
{
	return setting <= 0 ? Corner::TopLeft : setting >= 3 ? Corner::BottomRight : Corner(setting);
}

struct Lines
{
	char text[kMaxLines][kLineSize]{};
	uint32_t count = 0;
};

// The overlay's text for `detail` (detail_of). Units and their usual short names only, as in the stock statistics: the
// overlay is a measuring tool of the console. `memory_mb` 0: unknown, no line.
inline Lines describe(const Summary& s, int detail, uint32_t memory_mb)
{
	Lines out;
	if (detail <= 0)
		return out;
	const auto line = [&out](const char* fmt, auto... args) {
		std::snprintf(out.text[out.count++], kLineSize, fmt, args...);
	};
	if (!s.frames)
	{
		line("FPS -");
		return out;
	}
	const double fps = per_second(s.frames, s.span_us);
	const double low = per_second(1, s.low1_us);
	const double mean_ms = s.mean_us / 1000.0;
	if (detail == 1)
	{
		line("FPS %.0f  %.1f ms  1%% %.0f", fps, mean_ms, low);
		return out;
	}
	line("FPS %.0f  1%% low %.0f", fps, low);
	line("%.1f ms  p99 %.1f  max %.1f", mean_ms, s.p99_us / 1000.0, s.max_us / 1000.0);
	line("spikes %u / %.0f s", s.spikes, s.span_us / 1000000.0);
	if (memory_mb)
		line("RAM %u MB", memory_mb);
	return out;
}
} // namespace frame_stats
} // namespace coop
