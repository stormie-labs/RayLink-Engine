#include "stdafx.h"
#include "coop_alife.h"
#include "coop_manager.h"
#include "xrCoop/coop_mode.h"
#include "coop_world.h"
#include "coop_entities.h"
#include "coop_join.h"
#include "coop_levels.h"

#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"

namespace coop
{
CALifeSimulator& alife_rw() { return *const_cast<CALifeSimulator*>(ai().get_alife()); }

float observer_distance(const Fvector& pos)
{
	const CSE_ALifeCreatureActor* actor = ai().alife().graph().actor();
	// a map server's actor is a ghost: it watches nothing (plan §1.6), the players of its level do
	float best = (actor && !ghost_actor()) ? actor->o_Position.distance_to(pos) : flt_max;
	const Mode& current = mode();
	if (!mgr().active() || !current.decides_here())
		return best;

	// A process that leads this level already has only its own peers in the proxy table.
	const bool check_remote_seats = !current.leads_level();

	for (u32 peer = 1; peer < kMaxPeerSlots; ++peer)
	{
		const u16 proxy = join::proxy_of_peer(peer);
		if (proxy == coop::kNoId || (check_remote_seats && current.where(peer) == Where::Away))
			continue; // F3a multilevel: a player on another level watches nothing here, whatever his coordinates say
		const CSE_ALifeDynamicObject* e = ai().alife().objects().object(proxy, true);
		if (!e)
			continue;
		const float d = e->o_Position.distance_to(pos);
		if (d < best)
			best = d;
	}
	return best;
}

bool squad::bound(const CSE_ALifeOnlineOfflineGroup& g)
{
	for (const auto& member : g.squad_members())
		if (!member.second)
			return false;
	return true;
}

float switch_distance(CSE_ALifeDynamicObject* e)
{
	// Offline updates eventually gather everyone at the leader. Until then a player can
	// approach a different member first. Use the same members that keep the squad online.
	if (mgr().active())
	{
		if (const auto* group = smart_cast<CSE_ALifeOnlineOfflineGroup*>(e))
		{
			float nearest = flt_max;
			for (const auto& member : group->squad_members())
				if (member.second)
					nearest = _min(nearest, observer_distance(member.second->o_Position));
			return nearest;
		}
	}
	return observer_distance(e->o_Position);
}

SwitchVote client_switch_vote(u16 id)
{
	if (!mgr().active() || mode().decides_world())
		return SwitchVote::Default;
	if (id == 0)
		return SwitchVote::Online; // our actor
	if (mode().leads_level())
		return levels::xfer_stock_rules(id) ? SwitchVote::Default : SwitchVote::Offline; // F3a: a map server's level is its own
	return entities::client_wants_online(id) ? SwitchVote::Online : SwitchVote::Offline;
}

SwitchVote switch_vote(const CSE_ALifeDynamicObject* e)
{
	if (mgr().active() && !mode().decides_world())
		return client_switch_vote(e->ID);
	// The dedicated host's actor is a ghost (ghost_actor): it watches nothing, so observer_distance is flt_max for every object, the
	// ghost itself included, and nothing brought it online. Without its object on the client of this process there is no g_actor,
	// world_up() is false and no session starts: live 2026-11-12 on b44 (alife actor on fake_start, online false, db.actor nil), and
	// the unexplained "the session did not come up" of 2026-11-01. A map server's ghost comes online as the actor of a client
	// (client_switch_vote); this one has nobody to vote for it.
	if (g_coop_dedicated && e == ai().alife().graph().actor())
		return SwitchVote::Online;
	if (world::is_player_character(e) && !(mgr().active() && mode().decides_world() && join::host_player_in_world(e->ID)))
		return SwitchVote::Offline; // W9: his player is not in the session (or still loading)
	return SwitchVote::Default;
}
} // namespace coop
