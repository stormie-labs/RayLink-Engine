// Anomaly Coop - the creature-type objects an EntitySnapshot round walks (xrGame/coop/coop_snapshots.cpp
// host_send_snapshots), kept as a list instead of a walk over every object of the level (PERF-3: ~2 530 online objects on
// a player's machine, ~300 of them creatures, 15 rounds a second).
//
// The round must write the same creatures in the same order as the walk over every object did, so the list keeps the
// order of the engine's object list (xrEngine/xr_object_list.cpp). That list is two vectors walked one after the other,
// objects_active then objects_sleeping. An object enters a vector only at its end (Create, o_activate, o_sleep) and leaves
// it by an erase that keeps the others' order (o_remove, Destroy); nothing else changes them. So within a vector the
// objects stand in the order they were put there, and object_order::place gives each put a value that grows, with the
// sleeping vector's values above all of the active one's: of two objects in the list, the one with the lower value comes
// first in the walk. CObjectList stores the value in the object (CObject::coop_o_order, through object_order::put); Index
// sorts by it when it is read.
//
// Which objects the list holds is the caller's: xrGame adds a creature-type object after its net_Spawn succeeded and
// removes it in its net_Destroy, both on the call path of the object list's own change (CLevel::g_sv_Spawn after Create;
// before Destroy in the destroy queue, Unload and a failed spawn).
//
// Pure C++17, no engine dependencies (tests/test_puppet_index.cpp). Main thread.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace coop
{
namespace object_order
{
// Added to the value of an object in objects_sleeping: the whole of objects_active comes before it in the walk.
constexpr uint64_t kSleeping = uint64_t(1) << 63;

// The value of an object CObjectList puts at the end of objects_active (sleeping false) or objects_sleeping (sleeping true);
// `serial` is the list's own counter (it never reaches kSleeping: one put a nanosecond would take 292 years).
inline uint64_t place(uint64_t& serial, bool sleeping)
{
	return (sleeping ? kSleeping : 0) | ++serial;
}

// CObjectList's hook right after it puts `object` at the end of objects_active or objects_sleeping: the object's
// coop_o_order takes the next value. A null object (a failed Create) gets none and the counter does not move.
template <class Object>
void put(Object* object, uint64_t& serial, bool sleeping)
{
	if (object)
		object->coop_o_order = place(serial, sleeping);
}
} // namespace object_order

namespace puppet_index
{
constexpr size_t kSame = size_t(-1);

// Where two sequences first differ: kSame when they are equal, else the first index whose elements differ or the length of
// the shorter one.
template <class A, class B>
size_t first_difference(const A& a, const B& b)
{
	const size_t n = a.size() < b.size() ? a.size() : b.size(); // not std::min: windows.h may define a min macro
	for (size_t i = 0; i < n; ++i)
		if (!(a[i] == b[i]))
			return i;
	return a.size() == b.size() ? kSame : n;
}

template <class Object>
class Index
{
public:
	struct Entry
	{
		Object* object;
		uint64_t order; // the object's coop_o_order when ordered() last read it
	};

	// The object came into the level (its net_Spawn succeeded). An object already listed stays one entry.
	void add(Object* object)
	{
		for (const Entry& e : m_entries)
			if (e.object == object)
				return;
		m_entries.push_back({object, 0});
	}

	// The object leaves the level (its net_Destroy): its entry goes, the others keep their order. False if it was not listed.
	bool remove(Object* object)
	{
		for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
			if (it->object == object)
			{
				m_entries.erase(it);
				return true;
			}
		return false;
	}

	// The listed objects in the order of the walk: `order_of(const Object&)` returns the object's current coop_o_order. Every value
	// is read again (an object moves between the vectors while it lives); the entries are sorted only if one moved. Values are
	// unique, so the order is the walk's whatever the order of the adds.
	template <class OrderOf>
	const std::vector<Entry>& ordered(OrderOf&& order_of)
	{
		bool sorted = true;
		uint64_t last = 0;
		for (Entry& e : m_entries)
		{
			e.order = order_of(static_cast<const Object&>(*e.object));
			if (e.order < last)
				sorted = false;
			last = e.order;
		}
		if (!sorted)
		{
			std::sort(m_entries.begin(), m_entries.end(), [](const Entry& a, const Entry& b) { return a.order < b.order; });
			++m_sorts;
		}
		return m_entries;
	}

	size_t size() const { return m_entries.size(); }
	uint64_t sorts() const { return m_sorts; } // ordered() calls that had to sort
	void clear() { m_entries.clear(); }

private:
	std::vector<Entry> m_entries;
	uint64_t m_sorts = 0;
};
} // namespace puppet_index
} // namespace coop
