// Ядро: без проверок режима (docs/MODES.md)
// Anomaly Coop — what the session's frame (xrGame/coop/coop_sync.cpp sync::frame) costs, for coop_status: the whole frame, its
// costly parts and every row of its pass, each a count of runs, their time and the longest one, since the session started. Fixed
// members, no heap: a part is two reads of the steady clock, a row of the pass one (the reads chain from row to row). Nothing is
// printed per frame; coop_status prints the book when asked, a row only when its longest run passed kStepPeakPrintUs.
//
// Pure C++17, no engine dependencies (tests/test_mode_audience.cpp). Main thread.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace coop
{
namespace frame_costs
{
// The timed parts. Snapshots is a part of Entities (the decider's NPC snapshots, timed only when a round is built).
enum class Part : uint8_t
{
	Frame, // the whole of sync::frame
	Players,
	Items,
	Entities,
	Snapshots,
	Events,
	Reconcile,
	Objects,
	Mode, // the mode's own frame
	Count,
	None = Count, // a step that is not timed: no clock is read
};

inline const char* part_name(Part p)
{
	switch (p)
	{
	case Part::Frame: return "frame";
	case Part::Players: return "players";
	case Part::Items: return "items";
	case Part::Entities: return "entities";
	case Part::Snapshots: return "snapshots";
	case Part::Events: return "events";
	case Part::Reconcile: return "reconcile";
	case Part::Objects: return "objects";
	case Part::Mode: return "mode";
	case Part::Count: break;
	}
	return "?";
}

// Runs of one part: how many, their time in all, the longest (us; saturates at UINT32_MAX).
struct Tally
{
	uint64_t samples = 0;
	uint64_t total_us = 0;
	uint32_t peak_us = 0;

	void add(uint64_t us)
	{
		++samples;
		total_us += us;
		const uint32_t u = us >= UINT32_MAX ? UINT32_MAX : uint32_t(us);
		if (u > peak_us)
			peak_us = u;
	}
	// ms per run
	double avg_ms() const { return samples ? double(total_us) / double(samples) / 1000.0 : 0.0; }
	double peak_ms() const { return double(peak_us) / 1000.0; }
};

// The most rows the frame pass may have (sync::frame checks its table against it when it compiles).
constexpr size_t kMaxSteps = 48;
// A row whose longest run passed this many us is printed by name: one run that long is a stall a player can see.
constexpr uint32_t kStepPeakPrintUs = 1000;

struct Book
{
	Tally parts[size_t(Part::Count)];
	Tally steps[kMaxSteps]; // the rows of the frame pass, by their index in its table
	// Snapshot rounds that were due with nobody to receive them (Mode::delivers_to_anyone): nothing read, nothing built.
	uint64_t snapshot_skips = 0;

	Tally& operator[](Part p) { return parts[size_t(p)]; }
	const Tally& operator[](Part p) const { return parts[size_t(p)]; }
	// ms of a tally per frame of the session (its time over the frames timed, whether it ran in them or not); 0 before a frame.
	double per_frame_ms(const Tally& t) const
	{
		const uint64_t frames = parts[size_t(Part::Frame)].samples;
		return frames ? double(t.total_us) / double(frames) / 1000.0 : 0.0;
	}
	double per_frame_ms(Part p) const { return per_frame_ms(parts[size_t(p)]); }
	// One run of row `row` of the frame pass took `us`: into the row's tally, and into its part's when the row is a timed part.
	void step(size_t row, Part part, uint64_t us)
	{
		if (row < kMaxSteps)
			steps[row].add(us);
		if (part != Part::None)
			parts[size_t(part)].add(us);
	}
	void reset() { *this = Book(); }
};

// Calls out(row, tally) for each of the first `rows` rows (at most kMaxSteps) whose longest run passed kStepPeakPrintUs, in row
// order; returns how many there were.
template <typename Out>
size_t peak_steps(const Book& b, size_t rows, Out&& out)
{
	size_t over = 0;
	for (size_t row = 0; row < rows && row < kMaxSteps; ++row)
		if (b.steps[row].peak_us > kStepPeakPrintUs)
		{
			++over;
			out(row, b.steps[row]);
		}
	return over;
}

// us of the steady clock
inline uint64_t now_us()
{
	using namespace std::chrono;
	return uint64_t(duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

// Times its own life into book[part]; Part::None reads no clock and adds nothing.
class Scope
{
public:
	Scope(Book& book, Part part) : m_book(book), m_part(part), m_start(part == Part::None ? 0 : now_us()) {}
	~Scope()
	{
		if (m_part == Part::None)
			return;
		const uint64_t end = now_us();
		m_book[m_part].add(end > m_start ? end - m_start : 0);
	}
	Scope(const Scope&) = delete;
	Scope& operator=(const Scope&) = delete;

private:
	Book& m_book;
	Part m_part;
	uint64_t m_start;
};

// Times the rows of one pass, one clock read per row that ran: a row's time runs from the end of the row before it that ran (or
// from the clock's start) to its own end. A row that did not run is not done() and has no sample; the gate check between two rows
// counts in the next row's time.
class StepClock
{
public:
	explicit StepClock(Book& book) : m_book(book), m_at(now_us()) {}
	void done(size_t row, Part part)
	{
		const uint64_t end = now_us();
		m_book.step(row, part, end > m_at ? end - m_at : 0);
		m_at = end;
	}
	StepClock(const StepClock&) = delete;
	StepClock& operator=(const StepClock&) = delete;

private:
	Book& m_book;
	uint64_t m_at;
};
} // namespace frame_costs
} // namespace coop
