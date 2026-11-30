#pragma once

#include <bitset>

#include "coop_limits.h"
#include "coop_reconcile.h"

namespace coop::mirror_repair
{
constexpr uint8_t kProbe = 0x80; // StateDumpRequest with a requester identity after the roster repair bits
constexpr size_t kMaxSection = 63; // EntitySpawn's section fits in string64

enum class Verdict : uint8_t { Absent, Dead, Offline, OnlineBody, OnlineNobody };

struct Facts
{
	bool has_entity, alive, online, has_body;
};

constexpr Verdict decide(Facts f)
{
	if (!f.has_entity) { return Verdict::Absent; }
	if (!f.alive) { return Verdict::Dead; }
	if (!f.online) { return Verdict::Offline; }
	return f.has_body ? Verdict::OnlineBody : Verdict::OnlineNobody;
}

struct Identity
{
	uint32_t world = 0;
	uint16_t alife_spawn = kNoId;
	uint32_t body_spawn = 0;
	std::string section;

	bool operator==(const Identity& other) const
	{
		return world == other.world && alife_spawn == other.alife_spawn && body_spawn == other.body_spawn && section == other.section;
	}
	bool valid() const
	{
		return !section.empty() && section.size() <= kMaxSection && section.find('\0') == std::string::npos;
	}
	void write(Writer& w) const
	{
		w.u32(world);
		w.u16(alife_spawn);
		w.u32(body_spawn);
		w.str(section);
	}
	bool read(Reader& r)
	{
		world = r.u32();
		alife_spawn = r.u16();
		body_spawn = r.u32();
		const uint64_t n = r.varu();
		if (!r.ok() || !n || n > kMaxSection) { return false; }
		section.resize(size_t(n));
		return r.bytes(section.data(), section.size()) && valid();
	}
};

struct Probe
{
	uint16_t id = kNoId;
	uint8_t what = kProbe;
	Identity identity;

	bool valid() const { return id != 0 && id != kNoId && what == kProbe && identity.valid(); }
	bool write(Writer& w) const
	{
		if (!valid()) { return false; }
		w.u16(id);
		w.u8(what);
		identity.write(w);
		return true;
	}
	bool read(Reader& r)
	{
		id = r.u16();
		what = r.u8();
		return identity.read(r) && r.remaining() == 0 && valid();
	}
};

struct Reply
{
	uint16_t id = kNoId;
	Identity identity;
	Verdict verdict = Verdict::OnlineBody;

	bool valid() const
	{
		return id != 0 && id != kNoId && identity.valid() && verdict <= Verdict::OnlineNobody;
	}
	bool write(Writer& w) const
	{
		if (!valid()) { return false; }
		w.u16(id);
		identity.write(w);
		w.u8(uint8_t(verdict));
		return true;
	}
	bool read(Reader& r)
	{
		id = r.u16();
		if (!identity.read(r)) { return false; }
		verdict = Verdict(r.u8());
		return r.ok() && r.remaining() == 0 && valid();
	}
};

inline bool take_repair(reconcile::Queue& queue, limits::Pacer& pacer, uint64_t now, reconcile::Action& action)
{
	return queue.size() && pacer.take(Msg::StateDumpRequest, now) && queue.pop(action);
}

class Book
{
public:
	void world(uint32_t generation)
	{
		if (m_world != generation)
		{
			reset();
			m_world = generation;
		}
	}
	void reset()
	{
		m_seen.reset();
		clear_pending();
	}
	void clear_pending() { m_pending.clear(); }
	void forget(uint16_t id) { m_pending.erase(id); }
	bool seen(uint16_t id) const { return m_seen[id]; }

	bool enqueue(reconcile::Queue& queue, uint16_t id, const Identity& identity)
	{
		if (id == 0 || id == kNoId || seen(id) || identity.world != m_world || !identity.valid()) { return false; }
		const auto refused = queue.refused();
		queue.push(id, kProbe);
		if (queue.refused() != refused) { return false; }
		m_seen.set(id);
		m_pending.emplace(id, Pending{identity, false});
		return true;
	}
	bool sent(uint16_t id, const Identity* current)
	{
		const auto it = m_pending.find(id);
		if (it == m_pending.end() || it->second.sent) { return false; }
		if (!current || !(it->second.identity == *current))
		{
			m_pending.erase(it);
			return false;
		}
		it->second.sent = true;
		return true;
	}
	bool accept(uint16_t id, const Identity& echoed, const Identity& current)
	{
		const auto it = m_pending.find(id);
		if (it == m_pending.end() || !it->second.sent || !(it->second.identity == echoed)) { return false; }
		const bool matches = echoed == current;
		if (matches) { m_pending.erase(it); }
		return matches;
	}

private:
	struct Pending { Identity identity; bool sent; };
	uint32_t m_world = 0;
	std::bitset<size_t(kNoId) + 1> m_seen; // at most one entry per wire id and world
	std::map<uint16_t, Pending> m_pending;
};
} // namespace coop::mirror_repair
