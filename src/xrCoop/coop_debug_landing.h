// A confirmed debug destination requires both a walkable column and room for
// the actor. Search the closest ring first. The game supplies the collision probe.
#pragma once
#include "coop_arrival.h"

namespace coop::debug::landing
{
constexpr float kCampClearance = 2.f;
constexpr uint64_t kLifetimeMs = 240000; // includes a group vote and loading

template <class Clear>
inline bool find(const arrival::Point& at, bool camp, const arrival::Ground& ground, Clear clear, arrival::Point& out)
{
	const auto try_point = [&](float dx, float dz) {
		arrival::Point candidate;
		float y = 0.f;
		uint32_t vertex = 0;
		const arrival::Point test{at.x + dx, at.y, at.z + dz};
		if (!arrival::on_ground(test, ground, candidate, y, vertex) || !clear(candidate, vertex))
		{
			return false;
		}
		out = candidate;
		return true;
	};
	if (!camp && try_point(0.f, 0.f))
	{
		return true;
	}
	constexpr float diagonal = 0.707107f;
	constexpr float directions[][2] = {{1.f, 0.f}, {-1.f, 0.f}, {0.f, 1.f}, {0.f, -1.f},
	    {diagonal, diagonal}, {-diagonal, diagonal}, {diagonal, -diagonal}, {-diagonal, -diagonal}};
	constexpr float radii[] = {0.75f, 1.5f, kCampClearance, 3.f, 4.f};
	for (const float radius : radii)
	{
		if (camp && radius < kCampClearance)
		{
			continue;
		}
		for (const auto& d : directions)
		{
			if (try_point(d[0] * radius, d[1] * radius))
			{
				return true;
			}
		}
	}
	return false;
}

// A map load replaces the requesting player's Lua state. Keep just one point,
// only in that process, until the first landing on the authorised map.
class Ticket
{
public:
	bool busy(uint64_t now) const { return m_armed && now - m_at < kLifetimeMs; }
	bool arm(uint32_t level, arrival::Point target, bool camp, uint64_t now)
	{
		if (busy(now))
		{
			return false;
		}
		m_level = level;
		m_target = target;
		m_camp = camp;
		m_at = now;
		m_armed = true;
		return true;
	}
	bool take(uint32_t level, bool near_anchor, uint64_t now, arrival::Point& out, bool& camp)
	{
		const bool valid = busy(now) && m_level == level && near_anchor;
		m_armed = false;
		if (valid)
		{
			out = m_target;
			camp = m_camp;
		}
		return valid;
	}
	bool armed() const { return m_armed; }

private:
	uint32_t m_level = 0;
	uint64_t m_at = 0;
	arrival::Point m_target;
	bool m_camp = false;
	bool m_armed = false;
};
} // namespace coop::debug::landing
