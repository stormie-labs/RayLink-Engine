// Anomaly Coop - personal map zones: a zone a client's map script creates for him alone.
// A map script may put a zone under every pin, waypoint and right click on the PDA map: alife_create(section, pos, lvid, gvid)
// with no parent, and a map spot of the player's own on it (CMapLocation::Update needs a real server object under the spot's
// id). On a client that create went to the host's request path, which only knows items in the own inventory: nil, no
// right-click menu on the map, no pin. The host's zone would be everybody's too (its entity reaches all clients), and the spot
// is private. Which sections are such zones is the script's to say: it registers them (coop.personal_section) on every
// machine, and with none registered no create is personal.
// So the client makes the zone here and only here: under an id of the lease the host lent him (coop_id_lease.h ClientPool),
// registered in his ALife copy, never asked of the host, never in a roster or a save (flCanSave off). The id leaves the lease
// for good: the client tells the host (Msg::IdLeaseKeep, coop_id_lease.h HostLeases::keep), which keeps it for him outside his
// lease and tops the lease up again, so zones never eat the ids of his items. Releasing a zone takes it out of his copy, and
// its id stays his, for the next zone (reserved again in his generator): the host is told nothing more. He keeps at most
// lease::kMaxKeptIds such ids; the first ones come from his lease, which keeps kKeepForItems ids for the items he creates.
// With no id to spare a zone is not made and the call answers nil, as before.
// Pure C++17, header-only, no engine dependencies: used by the engine and by the unit-test exe.
#pragma once

#include "coop_id_lease.h"
#include "coop_ids.h"
#include "coop_spawn.h"
#include "coop_validate.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace coop
{
namespace zones
{
using coop::kNoId;
// Ids of the lease a zone never takes: the player's own items (alife():create into his actor) need them at once.
constexpr size_t kKeepForItems = 8;
constexpr size_t kMaxSections = 32; // personal sections a process keeps

// The sections whose parentless create stays on the machine of whoever made it, as the scripts that make them register them.
class Sections
{
public:
	// An invalid resource name or a full registry is refused. Repeating an existing section adds nothing.
	bool add(std::string section)
	{
		if (section.find('\0') != std::string::npos || !validate::resource_name_ok(section.c_str(), spawn::kMaxSection))
			return false;
		if (has(section))
			return true;
		if (m_sections.size() >= kMaxSections)
			return false;
		m_sections.emplace(std::move(section));
		return true;
	}

	bool has(std::string_view section) const { return m_sections.find(section) != m_sections.end(); }
	size_t size() const { return m_sections.size(); }
	void clear() { m_sections.clear(); }

private:
	std::set<std::string, std::less<>> m_sections;
};

// A create (alife():create(section, pos, lvid, gvid), the id of its parent kNoId when it has none) a client makes a personal
// zone of: no parent, a registered section. Into the actor (or any holder) it is an item's create, whatever its section.
inline bool wants(const Sections& sections, std::string_view section, uint16_t parent)
{
	return parent == kNoId && sections.has(section);
}

// Where the id of a released zone (or of one that was not made) went.
enum class Fate : uint8_t
{
	NotOurs, // not the id of a zone made here (or already released): nothing done
	Spare, // reserved again in the generator, kept for the next zone (the host keeps it for this player)
	Lost, // the generator would not reserve it (something here holds it): neither kept nor given back
	Lease, // a zone not made, whose id the host was not told of yet: still the lease's, the caller returns it there
};

class Book
{
public:
	struct Stats
	{
		uint64_t issued = 0, retired = 0, refused = 0, lost = 0, reused = 0, reported = 0;
	};

	// The id for a new zone: a spare one first (the host keeps it for us already), else one out of `pool` (fewer than
	// kKeepForItems would be left, or lease::kMaxKeptIds kept already: kNoId). A pool id is reported to the host
	// (take_unsent).
	uint16_t issue(lease::ClientPool& pool)
	{
		if (!m_spare.empty())
		{
			const uint16_t id = m_spare.front();
			m_spare.pop_front();
			m_ids.insert(id);
			++m_stats.issued;
			++m_stats.reused;
			return id;
		}
		if (m_kept.size() >= lease::kMaxKeptIds || pool.size() <= kKeepForItems)
		{
			++m_stats.refused;
			return kNoId;
		}
		const uint16_t id = pool.take();
		if (id == kNoId)
		{
			++m_stats.refused;
			return kNoId;
		}
		m_ids.insert(id);
		m_kept.insert(id);
		m_unsent.push_back(id);
		++m_stats.issued;
		return id;
	}

	// An issued id the create could not use (no zone was made). One the host has not heard of goes back to the caller
	// (Fate::Lease: he returns it to the lease himself); one the host keeps already is kept for the next zone as a
	// released zone's id is (retire).
	template <class Reserve>
	Fate cancel(uint16_t id, Reserve&& reserve)
	{
		if (!m_ids.count(id))
			return Fate::NotOurs;
		const auto unsent = std::find(m_unsent.begin(), m_unsent.end(), id);
		if (unsent != m_unsent.end())
		{
			m_unsent.erase(unsent);
			m_ids.erase(id);
			m_kept.erase(id);
			return Fate::Lease;
		}
		return retire(id, std::forward<Reserve>(reserve));
	}

	// A zone of ours that goes with its world (the client leaves it): out of the book, its id goes with that world's pool.
	bool forget(uint16_t id)
	{
		if (!m_ids.erase(id))
			return false;
		m_kept.erase(id);
		const auto unsent = std::find(m_unsent.begin(), m_unsent.end(), id);
		if (unsent != m_unsent.end())
			m_unsent.erase(unsent);
		return true;
	}

	bool has(uint16_t id) const { return m_ids.count(id) != 0; }
	bool spare_has(uint16_t id) const { return std::find(m_spare.begin(), m_spare.end(), id) != m_spare.end(); }
	size_t size() const { return m_ids.size(); }
	size_t spare() const { return m_spare.size(); }
	size_t kept() const { return m_kept.size(); }
	const Stats& stats() const { return m_stats; }
	// A new world: its ids went with the old generator, the host forgot them with the old lease.
	void clear()
	{
		m_ids.clear();
		m_spare.clear();
		m_kept.clear();
		m_unsent.clear();
	}

	// The zone under `id` is released (its object is out of the ALife copy and the generator has the id free):
	// reserve(id) takes it in the generator again (true: done). Then it is a spare, last in line for the next zone.
	template <class Reserve>
	Fate retire(uint16_t id, Reserve&& reserve)
	{
		if (m_ids.erase(id) == 0)
			return Fate::NotOurs;
		++m_stats.retired;
		if (!reserve(id))
		{
			++m_stats.lost;
			m_kept.erase(id);
			const auto unsent = std::find(m_unsent.begin(), m_unsent.end(), id);
			if (unsent != m_unsent.end())
				m_unsent.erase(unsent);
			return Fate::Lost;
		}
		m_spare.push_back(id);
		return Fate::Spare;
	}

	// The pool ids taken for zones that the host has not been told of yet, at most `max`, in the order they were taken
	// (Msg::IdLeaseKeep). Out of the list once returned: the message is reliable.
	std::vector<uint16_t> take_unsent(size_t max)
	{
		const size_t n = std::min(max, m_unsent.size());
		std::vector<uint16_t> out(m_unsent.begin(), m_unsent.begin() + std::ptrdiff_t(n));
		m_unsent.erase(m_unsent.begin(), m_unsent.begin() + std::ptrdiff_t(n));
		m_stats.reported += n;
		return out;
	}

private:
	std::set<uint16_t> m_ids; // the zones alive
	std::deque<uint16_t> m_spare; // released zones' ids, reserved here, for the next zone
	std::set<uint16_t> m_kept; // every id the host keeps (or will keep) for us: alive and spare, at most lease::kMaxKeptIds
	std::vector<uint16_t> m_unsent; // pool ids taken for zones, still to report in an IdLeaseKeep
	Stats m_stats;
};
} // namespace zones
} // namespace coop
