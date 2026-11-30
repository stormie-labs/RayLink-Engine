// Player-facing offline transitions and seat resolution when a map server gives up authority.
#pragma once

#include "../coop_levels_rules.h"
#include "../coop_writer_rules.h"

namespace coop::levels::handback
{
// Children and squad members follow their root. An independent body still has a root even after death.
constexpr bool publish_offline(bool online, bool departing_hold, const writer::RootFacts& root, uint16_t id, uint16_t unit)
{
	return online && departing_hold && root.root == id && unit == id && root.kind != writer::RootKind::Character;
}

constexpr bool reclaim_covers(uint32_t held_gen, uint32_t through_gen)
{
	return held_gen <= through_gen;
}

// The Server step queues switches after the entity flush. The next frame's entity pass must run first.
class OfflineFlush
{
public:
	void queued(uint32_t frame)
	{
		m_frame = frame;
		m_queued = true;
	}
	bool pending(uint32_t frame) const { return m_queued && m_frame == frame; }
	void reset() { m_queued = false; }

private:
	uint32_t m_frame = 0;
	bool m_queued = false;
};

constexpr bool may_stop(bool all_returned, bool drain_deadline, bool offline_pending)
{
	return (all_returned || drain_deadline) && !offline_pending;
}

enum class Retirement { None, Stopped, Lost };

constexpr Retirement retirement_of(ServerState state, bool forced)
{
	if (state == ServerState::Off || state == ServerState::Lost)
		return Retirement::None;
	return state == ServerState::Stopping && !forced ? Retirement::Stopped : Retirement::Lost;
}

constexpr bool reset_seat(Retirement retirement, bool same_world, bool live)
{
	return retirement != Retirement::None && same_world && live;
}

constexpr bool ready_for_arrivals(ServerState state)
{
	return state == ServerState::Ready || state == ServerState::Serving || state == ServerState::Draining;
}
} // namespace coop::levels::handback
