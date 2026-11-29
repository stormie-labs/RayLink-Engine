// Anomaly Coop — the stretches in which a game's main thread stands still in the device's own work, as lines of its log: a
// window switch (CRenderDevice::OnWM_Activate), a monitor enumeration (fill_vid_monitor_list) and any stretch without a frame
// (the freeze watcher, mt_FreezeThread). A stretch of kLongMs or more is one a session's peers can notice: the transport's
// helper answers for a silent main thread only under a link hold (coop_link_hold.h). Each is told with the steady clock the
// transport's own lines carry (coop_session.cpp), the one all processes of a machine share, so the two can be laid side by
// side. A shorter stretch prints nothing: no frame writes a line.
// Pure C++17, header-only, no engine dependencies: used by xrEngine/device.cpp, xrEngine/MonitorList.cpp and the unit-test
// exe (tests/test_device_stalls.cpp).
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>

namespace coop
{
namespace device
{
// ms of the steady clock (std::chrono::steady_clock), as in the transport's lines.
inline uint64_t steady_ms()
{
	using namespace std::chrono;
	return uint64_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// A window switch or a monitor enumeration this long or longer gets a line: the transport's helper lets a link go without
// service after a second of a silent main thread (coop_transport.cpp kOwnerAliveMs).
constexpr uint32_t kLongMs = 1000;

// ms from `from_ms` to `to_ms`: 0 for a clock read out of order, at most UINT32_MAX.
constexpr uint32_t span_ms(uint64_t from_ms, uint64_t to_ms)
{
	return to_ms <= from_ms ? 0 : to_ms - from_ms >= UINT32_MAX ? UINT32_MAX : uint32_t(to_ms - from_ms);
}

// A line, or the tail of one, for the log; empty: nothing to tell. Only the first byte is set when it stays empty: the
// freeze watcher's began() runs once per pass of the main thread's loop.
struct Text
{
	char text[160];
	Text() { text[0] = '\0'; }
	explicit operator bool() const { return text[0] != '\0'; }
};

// "<head> N ms (steady clock A to B ms)" for a stretch of kLongMs or more; empty for a shorter one.
inline Text took(const char* head, uint64_t from_ms, uint64_t to_ms)
{
	Text out;
	const uint32_t ms = span_ms(from_ms, to_ms);
	if (ms >= kLongMs)
		std::snprintf(out.text, sizeof(out.text), "%s %u ms (steady clock %llu to %llu ms)", head, unsigned(ms),
			static_cast<unsigned long long>(from_ms), static_cast<unsigned long long>(to_ms));
	return out;
}

// The freeze watcher's two lines: one when no pass of the main thread's loop has begun for the stock freeze limit
// (mt_FreezeThread: 5 s, 25 s while load steps are queued), one when the next pass begins, with the length of the stretch.
// Each stretch is told once, and only a stretch the first line told gets the second. The watcher marks the pass it told of
// in the same atomic word the main thread replaces at each pass, with one compare-exchange: a pass that begins while the
// watcher decides is either told as the end of the stretch or the stretch is never told at all.
// Threads: began() on the main thread only, stalled() on one watcher thread.
class FrameWatch
{
public:
	// Main thread, at the start of each pass of its loop. The line when this pass ends a stretch stalled() told of.
	Text began(uint64_t now_ms)
	{
		const uint64_t was = m_word.exchange(now_ms << 1);
		Text out;
		if (was & kTold)
		{
			const uint64_t from = was >> 1;
			std::snprintf(out.text, sizeof(out.text), "* device: frames run again after %u ms without one (steady clock %llu to "
				"%llu ms)", unsigned(span_ms(from, now_ms)), static_cast<unsigned long long>(from),
				static_cast<unsigned long long>(now_ms));
		}
		return out;
	}

	// The watcher thread. The line once when no pass has begun for `limit_ms` or more; nothing before the first pass.
	Text stalled(uint64_t now_ms, uint32_t limit_ms)
	{
		uint64_t word = m_word.load();
		Text out;
		if (word == 0 || (word & kTold))
			return out;
		const uint64_t from = word >> 1;
		const uint32_t ms = span_ms(from, now_ms);
		if (ms < limit_ms || !m_word.compare_exchange_strong(word, word | kTold))
			return out; // not yet, or a pass began meanwhile
		std::snprintf(out.text, sizeof(out.text), "! device: no frame has run for %u ms, the main thread stands still (steady "
			"clock %llu to %llu ms)", unsigned(ms), static_cast<unsigned long long>(from),
			static_cast<unsigned long long>(now_ms));
		return out;
	}

private:
	static constexpr uint64_t kTold = 1;
	// The steady ms of the last pass, shifted up by one bit; the low bit: the watcher told of the stretch after it. 0: no pass yet.
	std::atomic<uint64_t> m_word{0};
};
} // namespace device
} // namespace coop
