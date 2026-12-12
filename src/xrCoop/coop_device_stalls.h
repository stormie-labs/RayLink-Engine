// Anomaly Coop — the stretches in which a game's main thread stands still in the device's own work, as lines of its log: a
// window switch (CRenderDevice::OnWM_Activate), a monitor enumeration (fill_vid_monitor_list) and any stretch without a frame
// (the freeze watcher, mt_FreezeThread). A stretch of kLongMs or more is one a session's peers can notice: the transport's
// helper answers for a silent main thread only under a link hold (coop_link_hold.h). Each is told with the steady clock the
// transport's own lines carry (coop_session.cpp), the one all processes of a machine share, so the two can be laid side by
// side. A shorter stretch prints nothing: no frame writes a line. A stretch of hang_watchdog_sec closes the process (HangClock).
// Pure C++17, header-only, no engine dependencies: used by xrEngine/device.cpp, xrEngine/MonitorList.cpp,
// xrEngine/coop/coop_hang_watchdog.cpp and the unit-test exe (tests/test_device_stalls.cpp, tests/test_hang_watchdog.cpp).
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>

#include "coop_link_hold.h" // kLoadHoldMs: the longest single blocking stretch we wait for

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

	// Any thread: ms since the last pass began; 0 before the first pass.
	uint32_t standing_ms(uint64_t now_ms) const
	{
		const uint64_t word = m_word.load();
		return word ? span_ms(word >> 1, now_ms) : 0;
	}

private:
	static constexpr uint64_t kTold = 1;
	// The steady ms of the last pass, shifted up by one bit; the low bit: the watcher told of the stretch after it. 0: no pass yet.
	std::atomic<uint64_t> m_word{0};
};

// The hang watchdog (xrEngine/coop/coop_hang_watchdog.cpp, hang_watchdog_sec): a process whose main thread begins no pass of
// its loop for the limit writes a minidump and closes. kHangMaxSec bounds the setting.
constexpr uint32_t kHangDefaultSec = 60;
constexpr uint32_t kHangMaxSec = 3600;

// A look this much later than the one before it means the watchdog itself stood (the process frozen by a debugger or a suspend,
// a paused virtual machine, the PC asleep or hibernated): the main thread stood as long through no fault of its own.
constexpr uint32_t kLookGapMs = 5000;

// The watchdog's decision, one look a second on its own thread. A stretch counts from its pass (FrameWatch::standing_ms) or
// from the last look that found the frame standing legitimately (excused: announced blocking work, a load step, a modal loop
// of the window, a dialog, a debugger, a crash being handled, or a look more than kLookGapMs after the one before), whichever
// is later: a long load never adds up into a hang when it ends, a stopped clock never kills a healthy process, and an excuse
// of an earlier stretch does not carry into the next.
class HangClock
{
public:
	// One look at now_ms, every look (the watchdog off too); limit_s 0: off. True: the main thread hangs.
	bool hung(uint64_t now_ms, uint32_t standing_ms, bool excused, uint32_t limit_s)
	{
		m_counted_ms = 0;
		const bool watchdog_stood = m_look_ms && span_ms(m_look_ms, now_ms) > kLookGapMs;
		m_look_ms = now_ms;
		if (!limit_s || !standing_ms)
			return false;
		if (excused || watchdog_stood)
		{
			m_excused_ms = now_ms;
			return false;
		}
		const uint64_t pass_ms = now_ms - standing_ms;
		m_counted_ms = m_excused_ms >= pass_ms ? span_ms(m_excused_ms, now_ms) : standing_ms;
		return uint64_t(m_counted_ms) >= uint64_t(limit_s) * 1000;
	}

	// The ms the last look counted toward the limit.
	uint32_t counted_ms() const { return m_counted_ms; }

private:
	uint64_t m_look_ms = 0;
	uint64_t m_excused_ms = 0;
	uint32_t m_counted_ms = 0;
};

// The last stretch of blocking work the game announced (coop::on_blocking_work: a level load starts or runs a stage, a save is
// written, a level is torn down, the device resets, the window switches, a joining world is saved or written): it excuses
// the pass standing when it came for link_hold::kLoadHoldMs, as long as the link is held for it. An announcement made before
// the pass began excuses nothing: a pass that began after it means that work is over. It never excuses for good, so a save
// stuck forever is still a hang. Any thread marks; the watchdog reads.
class BlockingMark
{
public:
	void mark(uint64_t now_ms) { m_ms.store(now_ms ? now_ms : 1); }

	// True: the pass that began at pass_ms stands for announced work at now_ms.
	bool excuses(uint64_t pass_ms, uint64_t now_ms) const
	{
		const uint64_t at = m_ms.load();
		return at && at >= pass_ms && span_ms(at, now_ms) < link_hold::kLoadHoldMs;
	}

private:
	std::atomic<uint64_t> m_ms{0}; // steady ms of the last announcement; 0: none
};

// The first log line of a hang, written and flushed before the minidump: a dump of its own process stops every other thread
// of it and may never end.
inline Text hang_line(uint32_t counted_ms, uint32_t limit_s)
{
	Text out;
	std::snprintf(out.text, sizeof(out.text), "! [hang] the main thread has not finished a frame for %u s (hang_watchdog_sec "
		"%u): writing a minidump, then the process closes", counted_ms / 1000, limit_s);
	return out;
}

// The second line, after the dump; dump: its file name, empty or null when none was written.
inline Text hang_dump_line(const char* dump)
{
	Text out;
	if (dump && *dump)
		std::snprintf(out.text, sizeof(out.text), "! [hang] minidump %s", dump);
	else
		std::snprintf(out.text, sizeof(out.text), "! [hang] no minidump");
	return out;
}
} // namespace device
} // namespace coop
