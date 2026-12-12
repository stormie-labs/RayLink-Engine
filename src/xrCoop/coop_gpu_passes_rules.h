// Anomaly Coop — the GPU part of the performance overlay (perf_overlay 2): the time of the renderer's passes on the GPU and
// the video memory, as the renderer reports them (xrEngine/coop/coop_perf_overlay.h GpuReport). The DX11 renderer times the
// marks its passes already carry (the PIX event names) with timestamp queries made only while the overlay asks; the DX12
// renderer reports the pass times of its own frame trace. Nothing here runs while the overlay is off.
// Pure C++17, header-only, no engine dependencies: used by Layers/xrRender/coop/gpu_report.h, xrEngine/coop/coop_perf_overlay.cpp
// and the unit-test exe (tests/test_gpu_passes.cpp).
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace coop
{
namespace gpu_passes
{
constexpr uint32_t kNameSize = 32; // a pass name, with its terminator
constexpr uint32_t kMaxPasses = 32; // distinct passes in one report; the rest add to "other"
constexpr uint32_t kShown = 4; // the passes the overlay shows, the slowest first
constexpr uint32_t kMaxMarks = 64; // timed marks of one frame; each owns two timestamps
constexpr uint32_t kMaxDepth = 8; // the nesting the timer follows
constexpr uint32_t kSlots = 4; // frames in flight: a frame's results are read a few frames after it was drawn
constexpr uint32_t kLineSize = 64;

// One pass of a report: its mean GPU time per frame.
struct Pass
{
	char name[kNameSize];
	double us;
};

// The renderer's answer to the overlay. Times are means per frame over the frames since the previous answer.
struct Report
{
	uint32_t frames = 0; // frames behind the times; 0: no time yet
	double frame_us = -1; // the GPU time of the frame's timed work; below 0: unknown
	uint32_t passes = 0;
	Pass pass[kMaxPasses] = {};
	uint64_t vram_used = 0; // bytes; vram_budget 0: unknown
	uint64_t vram_budget = 0;
};

// An ASCII copy of a marker name; another character becomes '?'.
inline void narrow(const wchar_t* name, char (&out)[kNameSize])
{
	uint32_t i = 0;
	for (; name && name[i] && i + 1 < kNameSize; ++i)
		out[i] = name[i] >= 0x20 && name[i] < 0x7f ? char(name[i]) : '?';
	out[i] = '\0';
}

// A mark is shown as a pass when it is a child of an outermost mark, or an outermost mark without children: the outermost marks
// hold the others (the scene, the post process), so showing both would count the same work twice.
constexpr bool shown_as_pass(uint32_t depth, bool has_child)
{
	return depth == 1 || (depth == 0 && !has_child);
}

// µs between two GPU timestamps at `frequency` ticks a second; below 0 for a pair out of order or no frequency.
constexpr double ticks_us(uint64_t begin, uint64_t end, uint64_t frequency)
{
	return frequency == 0 || end < begin ? -1.0 : double(end - begin) * 1000000.0 / double(frequency);
}

// The marks of one frame as the renderer's markers nest. A mark takes timestamps 2 * i (begin) and 2 * i + 1 (end). A mark past
// kMaxMarks or kMaxDepth is skipped with its end and counted.
class FrameMarks
{
public:
	struct Mark
	{
		const wchar_t* name;
		uint32_t depth;
		bool has_child;
		bool closed;
	};

	void clear()
	{
		m_count = m_depth = m_too_deep = m_skipped = 0;
	}

	// The timestamp to write for this begin; -1: skipped.
	int begin(const wchar_t* name)
	{
		if (m_depth >= kMaxDepth)
		{
			++m_too_deep;
			++m_skipped;
			return -1;
		}
		if (m_depth && m_stack[m_depth - 1] >= 0)
			m_marks[m_stack[m_depth - 1]].has_child = true;
		if (m_count == kMaxMarks)
		{
			m_stack[m_depth++] = -1;
			++m_skipped;
			return -1;
		}
		const uint32_t index = m_count++;
		m_marks[index] = Mark{name, m_depth, false, false};
		m_stack[m_depth++] = int(index);
		return int(2 * index);
	}

	// The timestamp to write for this end; -1: its begin was skipped, or there was no begin.
	int end()
	{
		if (m_too_deep)
		{
			--m_too_deep;
			return -1;
		}
		if (!m_depth)
			return -1;
		const int index = m_stack[--m_depth];
		if (index < 0)
			return -1;
		m_marks[index].closed = true;
		return 2 * index + 1;
	}

	uint32_t count() const { return m_count; }
	uint32_t open() const { return m_depth + m_too_deep; }
	uint32_t skipped() const { return m_skipped; }
	const Mark& mark(uint32_t i) const { return m_marks[i]; }

private:
	Mark m_marks[kMaxMarks] = {};
	int m_stack[kMaxDepth] = {};
	uint32_t m_count = 0;
	uint32_t m_depth = 0;
	uint32_t m_too_deep = 0; // begins past kMaxDepth whose ends are still to come
	uint32_t m_skipped = 0;
};

// The frames in flight of the DX11 timer. A frame records into slot frame % kSlots and closes when the next frame begins; a
// closed slot is read once the GPU has its results. A slot still unread when its turn comes again is given up and counted.
class Slots
{
public:
	enum class State : uint8_t
	{
		Free,
		Recording,
		Closed
	};

	// The slot `frame` records into.
	uint32_t open(uint64_t frame)
	{
		const uint32_t slot = uint32_t(frame % kSlots);
		if (m_state[slot] != State::Free)
			++m_dropped;
		m_state[slot] = State::Recording;
		m_frame[slot] = frame;
		return slot;
	}

	void close(uint32_t slot)
	{
		if (m_state[slot] == State::Recording)
			m_state[slot] = State::Closed;
	}

	void read(uint32_t slot) { m_state[slot] = State::Free; }

	void clear()
	{
		for (State& s : m_state)
			s = State::Free;
		m_dropped = 0;
	}

	State state(uint32_t slot) const { return m_state[slot]; }
	uint64_t frame(uint32_t slot) const { return m_frame[slot]; }
	uint32_t dropped() const { return m_dropped; }

private:
	State m_state[kSlots] = {};
	uint64_t m_frame[kSlots] = {};
	uint32_t m_dropped = 0;
};

// The pass times between two answers: µs per name and the frames they came from.
class Tally
{
public:
	void add(const char* name, double us)
	{
		if (us < 0)
			return;
		for (uint32_t i = 0; i < m_count; ++i)
			if (!std::strcmp(m_rows[i].name, name))
			{
				m_rows[i].us += us;
				return;
			}
		if (m_count == kMaxPasses - 1)
		{
			m_other += us;
			return;
		}
		Pass& row = m_rows[m_count++];
		std::snprintf(row.name, sizeof(row.name), "%s", name);
		row.us = us;
	}

	// One frame done; frame_us: the GPU time of its timed work.
	void frame(double frame_us)
	{
		++m_frames;
		m_frame_us += frame_us > 0 ? frame_us : 0;
	}

	// Means per frame, the slowest pass first (equal times by name); vram fields are left to the caller.
	void report(Report& out) const
	{
		out.frames = m_frames;
		out.passes = 0;
		out.frame_us = m_frames ? m_frame_us / m_frames : -1;
		if (!m_frames)
			return;
		for (uint32_t i = 0; i < m_count; ++i)
		{
			out.pass[out.passes] = m_rows[i];
			out.pass[out.passes++].us /= m_frames;
		}
		if (m_other > 0)
		{
			Pass& other = out.pass[out.passes++];
			std::snprintf(other.name, sizeof(other.name), "other");
			other.us = m_other / m_frames;
		}
		std::sort(out.pass, out.pass + out.passes, [](const Pass& a, const Pass& b) {
			return a.us != b.us ? a.us > b.us : std::strcmp(a.name, b.name) < 0;
		});
	}

	void clear()
	{
		m_count = m_frames = 0;
		m_frame_us = m_other = 0;
	}

	uint32_t frames() const { return m_frames; }

private:
	Pass m_rows[kMaxPasses] = {};
	uint32_t m_count = 0;
	uint32_t m_frames = 0;
	double m_frame_us = 0;
	double m_other = 0;
};

// The overlay's GPU lines: the frame's GPU time and the video memory, then the slowest passes.
struct Lines
{
	char text[1 + kShown][kLineSize];
	uint32_t count = 0;
};

inline Lines describe(const Report& r)
{
	Lines out;
	char head[kLineSize];
	if (r.frames && r.frame_us >= 0)
		std::snprintf(head, sizeof(head), "GPU %.1f ms", r.frame_us / 1000.0);
	else
		std::snprintf(head, sizeof(head), "GPU -");
	if (r.vram_budget)
		std::snprintf(out.text[out.count++], kLineSize, "%s  VRAM %u / %u MB", head, uint32_t(r.vram_used >> 20),
			uint32_t(r.vram_budget >> 20));
	else
		std::snprintf(out.text[out.count++], kLineSize, "%s", head);
	if (!r.frames)
		return out;
	for (uint32_t i = 0; i < r.passes && i < kShown; ++i)
		std::snprintf(out.text[out.count++], kLineSize, "  %s %.2f ms", r.pass[i].name, r.pass[i].us / 1000.0);
	return out;
}
} // namespace gpu_passes
} // namespace coop
