// Anomaly Coop - a container a player reaches through another object.
//
// A mod may keep a container away from the place a player uses it: Hideout Furniture keeps the box of a workbench, a stove or an
// artefact harvester 50 m under the furniture and opens it from the furniture's dialog. The decider (co-op: the host; server: the
// map server of the player's level) checks a client's move into or out of a container, and a removal of an item inside one,
// against the player's reach to the container (coop_requests_moves.cpp host_move, host_destroy): such a box is never within it.
// The decider's Lua names the object the box is reached through (coop.items.reach_through) after its own check that the player
// is at that object; the reach is then measured at that object while it is there. Without a link nothing changes.
//
// One link per box and one per object (the furniture's new box replaces its old link). At most kMaxLinks: a link past them
// replaces the oldest, which is made again at that box's next open (a player always asks the decider before he opens it). A new
// world clears the book (the engine). Every number out of Lua goes through object_of.
// Pure C++17, header-only, no engine dependencies: used by the engine and the unit-test exe (tests/test_container_reach.cpp).
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>

#include "coop_ids.h"

namespace coop
{
namespace container_reach
{
constexpr uint16_t kNone = kNoId;
constexpr size_t kMaxLinks = 256; // boxes asked for in one world; more are linked again at their next open

// An object id as Lua gives it (a number): a whole number 1..0xfffe, else kNone. 0 is the decider's own actor.
inline uint16_t object_of(double v)
{
	if (!(v >= 1.0 && v <= 65534.0) || std::floor(v) != v)
		return kNone;
	return uint16_t(v);
}

class Book
{
public:
	// `box` is reached through `through`; its link, and any other box's link to `through`, are replaced, and it becomes the newest.
	// False, nothing kept: an id outside 1..0xfffe, or a box linked to itself.
	bool link(uint16_t box, uint16_t through)
	{
		if (box == 0 || box == kNone || through == 0 || through == kNone || box == through)
			return false;
		for (size_t i = 0; i < m_count;)
		{
			if (m_links[i].box == box || m_links[i].through == through)
				erase(i);
			else
				++i;
		}
		if (m_count == kMaxLinks)
		{
			erase(0);
			++m_evicted;
		}
		m_links[m_count++] = Link{box, through};
		return true;
	}

	// The box is reached at itself again. False: it had no link.
	bool unlink(uint16_t box)
	{
		for (size_t i = 0; i < m_count; ++i)
			if (m_links[i].box == box)
			{
				erase(i);
				return true;
			}
		return false;
	}

	// The object `box` is reached through, or kNone.
	uint16_t through(uint16_t box) const
	{
		for (size_t i = 0; i < m_count; ++i)
			if (m_links[i].box == box)
				return m_links[i].through;
		return kNone;
	}

	void clear() { m_count = 0; }
	size_t size() const { return m_count; }
	uint64_t evicted() const { return m_evicted; } // links the bound replaced, for the status line

private:
	struct Link
	{
		uint16_t box = kNone;
		uint16_t through = kNone;
	};

	// Keeps the order (oldest first): the bound replaces the oldest.
	void erase(size_t i)
	{
		for (size_t j = i + 1; j < m_count; ++j)
			m_links[j - 1] = m_links[j];
		--m_count;
	}

	Link m_links[kMaxLinks];
	size_t m_count = 0;
	uint64_t m_evicted = 0;
};
} // namespace container_reach
} // namespace coop
