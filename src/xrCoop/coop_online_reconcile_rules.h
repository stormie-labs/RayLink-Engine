#pragma once

#include "coop_ids.h"

namespace coop::online_reconcile
{
struct Stamp
{
	uint32_t epoch = 0;
	uint16_t level = kNoLevel;
};

constexpr bool matches(Stamp packet, Stamp world)
{
	return packet.level != kNoLevel && packet.epoch == world.epoch && packet.level == world.level;
}

class MarkerFence
{
public:
	bool accept(bool ready, Stamp marker, Stamp loaded)
	{
		if (!ready || m_applied || !matches(marker, loaded))
			return false;
		m_applied = true;
		return true;
	}

	void reset() { m_applied = false; }

private:
	bool m_applied = false;
};

constexpr bool switch_offline(uint16_t local_id, bool online, uint16_t parent, bool locally_written, bool listed)
{
	return online && parent == kNoId && local_id != 0 && local_id != kNoId && !locally_written && !listed;
}

enum class JoinAction { Wait, Flush, Rejoin };

constexpr JoinAction join_action(bool loaded, bool overflow)
{
	return overflow ? JoinAction::Rejoin : (loaded ? JoinAction::Flush : JoinAction::Wait);
}
} // namespace coop::online_reconcile
