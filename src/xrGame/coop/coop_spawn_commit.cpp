#include "stdafx.h"
#include "coop_spawn_commit.h"
#include "coop_alife.h"
#include "coop_entities.h"
#include "coop_entities_impl.h"
#include "coop_manager.h"
#include "coop_world.h"
#include "xrCoop/coop_mode.h"
#include "xrCoop/coop_spawn_commit_rules.h"
#include "Level.h"
#include "alife_simulator.h"
#include "xrServer.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "xrServer_Space.h"

#include <cstring>

namespace coop::spawn_commit
{
namespace
{
struct Pending
{
	const CSE_ALifeDynamicObject* entity;
	Attempt attempt;
	u64 started;
	bool squad;
	bool ready = false;
	bool stamped = false;
	bool awaiting_connection = false;
	Why why = Why::None; // the cause of a failed attempt, for its line
	u32 retries = 0;     // a squad member: the times its body was spawned again in this squad's commit
};

// One entry per valid local ALife ID. Prefetch workers only copy the packet bytes;
// the engine orders ALife and level hooks against the existing entities frame.
xr_map<u16, Pending> g_pending;
u64 g_token = 0; // Do not reuse tokens when a level or session is replaced.
constexpr u64 kMaxWaitMs = 30000; // Fails closed if the engine did not deliver a local packet.

Pending* pending(u16 id)
{
	const auto found = g_pending.find(id);
	return found == g_pending.end() ? nullptr : &found->second;
}

Pending* pending(const CSE_ALifeDynamicObject* e)
{
	Pending* p = pending(e->ID);
	return p && p->entity == e ? p : nullptr;
}

CSE_ALifeOnlineOfflineGroup* squad_of(const CSE_ALifeDynamicObject* e)
{
	const auto* member = smart_cast<const CSE_ALifeMonsterAbstract*>(e);
	if (!member || member->m_group_id == kNoId)
	{
		return nullptr;
	}
	return smart_cast<CSE_ALifeOnlineOfflineGroup*>(world::alife_entity(member->m_group_id));
}

u64 begin(const CSE_ALifeDynamicObject* e, bool squad)
{
	if (!mgr().active() || !tracks(true, mode().decides_here(), entities::client_applying()) ||
	    e->ID == 0 || e->ID == kNoId || mode().online_elsewhere(e->ID))
	{
		return 0;
	}
	const u64 token = ++g_token;
	g_pending.insert_or_assign(e->ID, Pending{e, {token}, mgr().now_ms(), squad});
	return token;
}

// Only appended to the local SendTo packet, never to saves or co-op wire data.
constexpr u64 kTrailerMagic = 0x434f4f505350574eull;
constexpr u32 kTrailerSize = 2 * sizeof(u64) + sizeof(u16);

struct Ticket
{
	u16 id = 0;
	u64 token = 0;
};

Ticket ticket(const NET_Packet& packet)
{
	if (packet.B.count < kTrailerSize + sizeof(u16) || packet.B.count >= NET_PacketSizeLimit ||
	    !g_pGameLevel || !Level().Server || (!mgr().active() && !g_token))
	{
		return {};
	}
	const auto* bytes = packet.B.data + packet.B.count - kTrailerSize;
	u64 magic;
	std::memcpy(&magic, bytes, sizeof(magic));
	if (magic != kTrailerMagic)
	{
		return {};
	}
	Ticket result;
	std::memcpy(&result.token, bytes + sizeof(magic), sizeof(result.token));
	std::memcpy(&result.id, bytes + sizeof(magic) + sizeof(result.token), sizeof(result.id));
	return result;
}

void fail(Pending& p, Why why)
{
	if (p.attempt.report(p.attempt.token, false))
	{
		p.why = why;
	}
}

void report(Ticket t, bool success, Why why)
{
	if (t.token)
	{
		if (Pending* p = pending(t.id); p && !p->squad && p->attempt.report(t.token, success) && !success)
		{
			p->why = why;
		}
	}
}

Result body_result(const CSE_ALifeDynamicObject* e)
{
	if (const Pending* p = pending(e))
	{
		if (!p->ready || p->attempt.result == Result::Wait)
		{
			return Result::Wait;
		}
		if (p->attempt.result == Result::Failed)
		{
			return Result::Failed;
		}
	}
	return e->m_bOnline && world::object_here(e->ID) != nullptr ? Result::Succeeded : Result::Failed;
}

bool has_pending_member(const CSE_ALifeOnlineOfflineGroup& group)
{
	for (const auto& member : group.squad_members())
	{
		if (member.second && pending(member.second))
		{
			return true;
		}
	}
	return false;
}

// The cause of a Failed body_result: the attempt's own, else its body is not here (an untracked member whose object is gone).
Why cause(const CSE_ALifeDynamicObject* e)
{
	const Pending* p = pending(e);
	return p && p->attempt.result == Result::Failed ? p->why : Why::Lost;
}

u32 retries_of(const CSE_ALifeDynamicObject* e)
{
	const Pending* p = pending(e);
	return p ? p->retries : 0;
}

void log_failure(const CSE_ALifeDynamicObject& e, Why why)
{
	::Msg("! [coop] spawn commit: %u [%s] has no committed body (%s); switching offline", u32(e.ID), e.s_name.c_str(),
	    why_text(why));
}

// One member's body again, with the stock pair the squad's own switch uses for it; the members that came keep theirs. False: no
// attempt tracks the new body, so nothing would decide it.
bool respawn_member(CSE_ALifeOnlineOfflineGroup& group, CSE_ALifeMonsterAbstract& member, u32 came)
{
	const u32 tries = retries_of(&member) + 1;
	::Msg("! [coop] spawn commit: %u [%s] of squad %u [%s] has no body (%s); spawning it again, try %u of %u (%u member(s) "
	      "have theirs)",
	    u32(member.ID), member.s_name.c_str(), u32(group.ID), group.s_name.c_str(), why_text(cause(&member)), tries, kMemberRetries,
	    came);
	alife_rw().remove_online(&member, false);
	alife_rw().add_online(&member, false);
	Pending* fresh = pending(&member);
	if (fresh)
	{
		fresh->retries = tries;
	}
	return fresh != nullptr;
}

void finish_squad(CSE_ALifeOnlineOfflineGroup& group)
{
	const Pending* opening = pending(&group);
	if (opening && !opening->ready)
	{
		return;
	}
	bool waiting = false;
	u32 failed = 0, spent = 0, came = 0;
	for (const auto& member : group.squad_members())
	{
		const Result r = member.second ? body_result(member.second) : Result::Failed;
		waiting = waiting || r == Result::Wait;
		came += r == Result::Succeeded ? 1 : 0;
		if (r == Result::Failed)
		{
			++failed;
			spent += member.second && member_retries(member.second->m_bOnline, retries_of(member.second)) ? 0 : 1;
		}
	}
	SquadStep step = squad_step(waiting, failed, spent, came);
	if (step == SquadStep::Retry)
	{
		bool tracked = true;
		for (const auto& member : group.squad_members())
		{
			if (member.second && body_result(member.second) == Result::Failed)
			{
				tracked = respawn_member(group, *member.second, came) && tracked;
			}
		}
		step = tracked ? SquadStep::Wait : SquadStep::Commit;
	}
	if (step == SquadStep::Wait)
	{
		return;
	}
	// No group switch in flight: it was online and published already when a member joined.
	const Action action = decide(failed || !came ? Result::Failed : Result::Succeeded, !opening);
	const bool rollback = action == Action::Rollback || action == Action::RollbackAndPublishOffline;
	const u32 total = u32(group.squad_members().size());
	for (const auto& member : group.squad_members())
	{
		if (!member.second)
		{
			continue;
		}
		if (rollback && body_result(member.second) == Result::Failed)
		{
			::Msg("! [coop] spawn commit: %u [%s] has no committed body (%s); squad %u [%s] switches offline whole, %u of %u member(s) "
			      "had a body",
			    u32(member.first), member.second->s_name.c_str(), why_text(cause(member.second)), u32(group.ID),
			    group.s_name.c_str(), came, total);
		}
		if (pending(member.second))
		{
			forget(member.first);
		}
	}
	forget(group.ID);
	if (rollback)
	{
		// The bound squad's stock offline path restores its registries and each member's children.
		group.switch_offline();
		if (action == Action::RollbackAndPublishOffline)
		{
			entities::host_on_switch(&group, false);
		}
	}
	else if (action == Action::PublishOnline)
	{
		entities::host_on_switch(&group, true);
	}
}
}

SwitchScope::SwitchScope(CSE_ALifeDynamicObject* e, bool update_registries) : id_(e->ID)
{
	// A bound member is completed by its squad (also one spawned again while its squad is online); stock legacy aggregate
	// members are not tracked here.
	if (update_registries || squad_of(e))
	{
		token_ = begin(e, false);
	}
}

SwitchScope::SwitchScope(CSE_ALifeOnlineOfflineGroup* squad) : id_(squad->ID), token_(begin(squad, true)) {}

SwitchScope::~SwitchScope()
{
	if (token_)
	{
		if (Pending* p = pending(id_); p && p->attempt.token == token_)
		{
			p->ready = true;
			if (!p->squad && !p->stamped && !p->awaiting_connection)
			{
				fail(*p, Why::NotSent);
			}
		}
	}
}

bool defer_local_spawn(const CSE_Abstract* e)
{
	if (g_pending.empty())
	{
		return false;
	}
	Pending* p = pending(e->ID);
	if (!p || p->entity != e || p->squad)
	{
		return false;
	}
	if (!p->stamped && p->attempt.accepts(p->attempt.token))
	{
		p->awaiting_connection = true;
	}
	return true;
}

bool stamp_local_spawn(NET_Packet& packet, const CSE_Abstract* e, bool local, bool connecting)
{
	if (g_pending.empty())
	{
		return true;
	}
	Pending* p = pending(e->ID);
	if (!p || p->entity != e || p->squad)
	{
		return true;
	}
	if (!local)
	{
		return connecting; // A remote connection keeps the stock bytes and cannot complete the local attempt.
	}
	if (p->stamped || !p->attempt.accepts(p->attempt.token) || !g_pGameLevel || !Level().bReady ||
	    packet.B.count + kTrailerSize >= NET_PacketSizeLimit)
	{
		return false; // Never queue an untagged local body for a tracked switch.
	}
	if (connecting && (!p->awaiting_connection || !Level().Server || world::alife_entity(e->ID) != e ||
	    Level().Server->ID_to_entity(e->ID) != e))
	{
		return false;
	}
	p->stamped = true;
	p->awaiting_connection = false;
	p->started = mgr().now_ms(); // Loading time before connection is not time spent waiting for a receipt.
	packet.w_u64(kTrailerMagic);
	packet.w_u64(p->attempt.token);
	packet.w_u16(e->ID);
	return true;
}

void discard(const NET_Packet& packet) { report(ticket(packet), false, Why::Dropped); }

Receipt::Receipt(NET_Packet& packet) : packet_(packet)
{
	const auto t = ticket(packet);
	id_ = t.id;
	token_ = t.token;
	if (token_)
	{
		packet_.B.count -= kTrailerSize;
		const Pending* p = pending(id_);
		stale_ = !p || p->squad || !p->attempt.accepts(token_) || world::alife_entity(id_) != p->entity ||
		    Level().Server->ID_to_entity(id_) != p->entity;
	}
}

Receipt::~Receipt()
{
	if (token_ && !deferred_)
	{
		packet_.B.count += kTrailerSize;
		if (!stale_)
		{
			report({id_, token_}, success_, Why::Refused);
		}
	}
}

bool Receipt::no_factory(const CSE_Abstract* e) const { return token_ && !e; }

bool Receipt::bad_read(bool read, CSE_Abstract*& e) const
{
	if (!token_ || (read && e->ID == id_))
	{
		return false;
	}
	F_entity_Destroy(e);
	return true;
}

void Receipt::defer()
{
	if (token_)
	{
		deferred_ = true;
		packet_.B.count += kTrailerSize;
	}
}

bool online_for_publication(const CSE_ALifeDynamicObject* e, bool stock_online_here)
{
	if (!stock_online_here || g_pending.empty())
	{
		return stock_online_here;
	}
	const auto* squad = smart_cast<const CSE_ALifeOnlineOfflineGroup*>(e);
	if (!squad)
	{
		squad = squad_of(e);
	}
	return published_online(stock_online_here, pending(e) != nullptr,
	    squad && (pending(squad) || has_pending_member(*squad)));
}

bool needs_offline_publication(const CSE_ALifeDynamicObject* e) { return !pending(e); }

void after_stock_online(CSE_ALifeDynamicObject* e)
{
	// Legacy aggregates use a different stock switch path and have no body of their own.
	if (entities::host_records() && !pending(e) && smart_cast<CSE_ALifeGroupAbstract*>(e))
	{
		entities::host_on_switch(e, true);
	}
}

void stock_offline(CSE_ALifeDynamicObject* e, bool publish)
{
	forget(e->ID);
	if (publish)
	{
		entities::host_on_switch(e, false);
	}
}

void forget(u16 id)
{
	if (!g_pending.empty())
	{
		g_pending.erase(id);
	}
}

void reset() { g_pending.clear(); }

void frame()
{
	if (g_pending.empty())
	{
		return;
	}
	// Stock offline callbacks can release or start another entity. Recheck the token before using a saved work item.
	xr_map<u16, u64> work;
	const u64 now = mgr().now_ms();
	for (auto it = g_pending.begin(); it != g_pending.end();)
	{
		const u16 id = it->first;
		Pending& p = it->second;
		const auto* e = smart_cast<const CSE_ALifeDynamicObject*>(world::alife_entity(id));
		if (!e || p.entity != e || !e->m_bOnline)
		{
			it = g_pending.erase(it);
			continue;
		}
		if (p.ready)
		{
			if (!p.squad && now - p.started >= kMaxWaitMs)
			{
				fail(p, p.awaiting_connection ? Why::NoConnection : Why::Timeout);
			}
			work.emplace(id, p.attempt.token);
		}
		++it;
	}
	for (const auto& item : work)
	{
		Pending* p = pending(item.first);
		if (!p || p->attempt.token != item.second)
		{
			continue;
		}
		auto* e = smart_cast<CSE_ALifeDynamicObject*>(world::alife_entity(item.first));
		if (!e || p->entity != e || !e->m_bOnline)
		{
			continue;
		}
		auto* squad = p->squad ? smart_cast<CSE_ALifeOnlineOfflineGroup*>(e) : squad_of(e);
		if (squad && squad->m_bOnline)
		{
			finish_squad(*squad);
			continue;
		}
		const Action action = decide(body_result(e), false);
		if (action == Action::Wait)
		{
			continue;
		}
		const Why why = cause(e);
		forget(e->ID);
		if (action == Action::PublishOnline)
		{
			entities::host_on_switch(e, true);
		}
		else if (action == Action::Rollback)
		{
			log_failure(*e, why);
			// Keep local authority so the normal ALife rules can retry; this was not an advertised handback.
			e->switch_offline();
		}
	}
}
}
