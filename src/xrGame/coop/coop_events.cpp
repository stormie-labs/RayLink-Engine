#include "stdafx.h"
#include "coop_events.h"
#include "coop_survival.h"
#include "coop_requests.h"
#include "coop_manager.h"
#include "xrCoop/coop_mode.h"
#include "coop_net.h"
#include "coop_join.h"
#include "coop_levels.h" // the echo of a map server's report (EchoOf, echo_now)
#include "coop_world.h"
#include "coop_sync.h"
#include "coop_entities.h"
#include "coop_alife.h"
#include "coop_remote.h"
#include "coop_hud_text.h"
#include "coop_story.h"
#include "coop_money.h" // client_on_actor_money
#include "coop_callgate.h" // F2 T12
#include "coop_monster_fx.h" // audit A5
#include "coop_items.h" // live report 2026-11-08: the owner's copy before a take
#include "coop_vehicles.h" // F5-VEH-3: F at a car asks its decider for a seat
#include "coop_vehicles_client.h" // a script's attach that the call gate lets run asks the same
#include "coop_wire_vec.h"
#include "xrCoop/coop_lua_errors.h" // lua_errors::LogBudget
#include "xrCoop/coop_rules.h"
#include "xrCoop/coop_reconcile.h"
#include "xrCoop/coop_object_identity.h" // live RL-UGYE-3WGE: one id, one object on a mirror
#include "xrCoop/coop_spawn_wait_rules.h" // TZ P104: a spawn waits while an object on its way out holds its id
#include "xrCoop/coop_spawn.h" // relays_as_local
#include "xrCoop/coop_death_order_rules.h"

#include "Level.h"
#include "Car.h"
#include "Actor.h"
#include "GameObject.h"
#include "script_game_object.h"
#include "entity_alive.h"
#include "Hit.h"
#include "eatable_item.h"
#include "Missile.h"
#include "CustomRocket.h"
#include "xrServer.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "xrServer_Objects_ALife.h"
#include "xrServer_Objects_ALife_Items.h"
#include "xrServer_Objects_ALife_Monsters.h"
#include "../xrServerEntities/xrMessages.h"

namespace coop
{
namespace events
{
void client_forget(u16 local_id);

namespace
{
constexpr u16 kActor = 0; // the local actor on every machine (the join swap keeps it at 0)
constexpr u32 kPendingTimeoutMs = 15000;
constexpr u32 kExtendMs = 30000; // D5: a holder change that timed out waits this much more, after asking again
constexpr u32 kDumpAfterMs = 1000;
constexpr u32 kLogBurst = 20;

// Host hooks run inside xrServer::OnMessage, which the game thread may call; frame() runs on
// the main thread. They never overlap in this engine, the lock only keeps that an assumption.
xrCriticalSection g_lock;

// ---------------------------------------------------------------- host state
// R32 W3 (design R32-final.md §1 W3): the level whose map server reported a change the world applies (levels::echo_now when it is
// recorded: the EchoOf of the report is over when the frame's flush sends it); reconcile::kNoEcho for a change of this process's own.
static_assert(reconcile::kNoEcho == levels::wire::kNoLevel, "R32 W3: no echo is no level");
struct ParentChange
{
	u16 old_parent = kNoId; // the parent before its first change since the last frame
	u16 echo = reconcile::kNoEcho;
};
struct Death
{
	u16 victim = kNoId;
	u16 killer = kNoId;
	u16 echo = reconcile::kNoEcho;
};
xr_map<u16, ParentChange> g_parent_changes; // item -> its change since the last frame
xr_vector<Death> g_deaths;
xr_vector<u16> g_local_destroyed;
xr_set<u16> g_local_relayed; // non-ALife entities announced with EntityLocal
xr_map<u16, u16> g_last_holder; // free item -> player character that dropped/threw it
xr_map<u16, Fvector> g_drop_positions; // item -> exact drop position asked for (drop_item_and_teleport)
xr_set<u16> g_visuals; // server entities that took a new visual since the last frame

// ---------------------------------------------------------------- client state
struct ParentTarget
{
	u16 parent = kNoId; // local numbering
	Fvector pos{};
	bool online = true;
	bool exact_pos = false; // the drop position was chosen (script teleport), not "at the hand"
	u64 since = 0;
	bool dump_asked = false;
	bool extended = false; // D5: item and holder were asked for again after the first timeout
	bool failed = false; // count a rejected attempt once; keep retrying until the bounded timeout
};
xr_map<u16, ParentTarget> g_parent_targets; // item (local id) -> where the host says it is

struct DeathPending
{
	u16 killer = kNoId;
	u32 epoch = 0;
	u64 since = 0;
	const CSE_Abstract* record = nullptr; // compared, never dereferenced after the record leaves the registry
	shared_str section;
};
xr_map<u16, DeathPending> g_death_targets;
xr_set<u16> g_death_asked; // D2: asked for again once each: the answer brings a new EntityDied, the roster does the rest

struct Counters
{
	// client router
	u64 spawns_forwarded = 0, spawns_refused = 0, destroys_forwarded = 0, destroys_blocked = 0;
	u64 moves_forwarded = 0, moves_blocked = 0, hits_forwarded = 0, hits_blocked = 0, actor_hits_blocked = 0, ability_hits = 0;
	u64 deaths_blocked = 0, other_blocked = 0, level_changes = 0, saves_blocked = 0, vehicles_blocked = 0;
	u64 vehicles_asked = 0; // F5-VEH-3: F at / in a car and a script's attach turned into a VehicleReq (coop_vehicles_client.cpp)
	u64 launches_forwarded = 0, launches_dropped = 0; // W3a: own rockets (ReqLaunch / old drop fallback)
	u64 echo_dropped = 0; // R4 4: spawns and world-object requests not made from reactions to the host's story
	// client apply
	u64 parent_applied = 0, parent_failed = 0, parent_timeouts = 0, deaths_applied = 0, deaths_expired = 0, local_spawns = 0,
	    local_destroys = 0, local_errors = 0, launches_applied = 0, launches_missed = 0;
	u64 visuals_applied = 0, visuals_offline = 0; // EntityVisual on a game object / on an offline server entity
	u64 dropped_before_live = 0; // R2 I2: world messages that came before we were live
	// host relay
	u64 parent_sent = 0, deaths_sent = 0, player_deaths = 0, local_spawn_sent = 0, local_destroy_sent = 0,
	    launches_relayed = 0, visuals_sent = 0;
} g_c;

// One id, one object on a mirror (xrCoop/coop_object_identity.h). The game thread; the resync list is read by frame().
identity::OncePerId g_spawn_once, g_export_once, g_update_once;
xr_vector<u16> g_update_resync; // local ids whose update did not fit their entity: the host is asked at the next frame
struct IdentityCounters
{
	u64 spawns_stale = 0, spawns_other_kind = 0, spawns_duplicate = 0, exports_unregistered = 0, exports_other_kind = 0,
	    updates_skipped = 0;
	u64 spawns_waited = 0, spawns_made_after_wait = 0, spawns_gave_up = 0; // TZ P104 (xrCoop/coop_spawn_wait_rules.h)
	u64 stale_copies_removed = 0, stale_objects_removed = 0; // stale copies taken out of the level (with what they held)
	u64 stale_objects_kept = 0; // what a stale copy held whose entity lives on: only taken out of it
	u64 events_held = 0;        // ownership events put back for a next frame (their game object was on its way out)
	u64 parents_waited = 0;     // holder changes from the decider that waited for a game object in their way
} g_ic;
spawn_wait::WaitBook g_spawn_wait; // TZ P104: frames each id waited for the object that holds it (game thread)
spawn_wait::WaitBook g_event_wait; // frames hand-overs to each id waited for its object on its way out (game thread)
spawn_wait::WaitBook g_parent_wait; // frames each item's holder change waited for a game object in its way (game thread)
lua_errors::LogBudget g_spawn_wait_log{kLogBurst};

lua_errors::LogBudget g_log{kLogBurst};
bool g_vehicle_note = false; // client: tell the player once per refused attempt (HUD from frame()); F5: a refused script attach

bool router_on()
{
	const Phase p = mgr().phase();
	return p == Phase::LoadingWorld || p == Phase::Live;
}

// Game object the server accepts in an ownership event (see is_object_valid_on_svclient).
CGameObject* valid_go(u16 id)
{
	CGameObject* go = world::object_here(id);
	return go && !go->object_removed() ? go : nullptr;
}

bool is_ours(u16 id) { return id != kNoId && root_of(id) == kActor; }

bool is_mirrored_creature(u16 id)
{
	return id != kActor && entities::is_mirrored(id) &&
	    smart_cast<CSE_ALifeCreatureAbstract*>(world::server_entity(id)) != nullptr;
}

void inject_item_event(u16 type, u16 dest, u16 item)
{
	NET_Packet P;
	CGameObject::u_EventGen(P, type, dest);
	P.w_u16(item);
	CGameObject::u_EventSend(P);
}

bool swallow(u64& counter)
{
	++counter;
	return true;
}

// ---------------------------------------------------------------- client router

bool filter_message(NET_Packet& P);

bool filter_spawn(NET_Packet& P)
{
	// R4 4: no spawn request from a reaction to a host broadcast (rules::client_echo). A host command's own spawn
	// (EntityLocal, with the host's id) goes to the local server as before; a spawn made while we apply the host's
	// story (an addon's info callback) is neither sent nor made here: world objects are the host's, and the host
	// runs that story with its own reactions.
	// Ruling F2-12: also a spawn into our own inventory (a new object is nobody's item yet): shared rewards are routed
	// by the task layer (W3c), a second one here would be a double reward.
	if (rules::client_echo(story::applying(), entities::client_applying(), false) == rules::Echo::Drop)
		return entities::client_applying() ? false : swallow(g_c.echo_dropped);
	u16 type;
	P.r_begin(type);
	string256 section;
	P.r_stringZ_s(section);
	CSE_Abstract* e = F_entity_Create(section);
	if (!e)
		return swallow(g_c.spawns_refused);
	P.r_pos = 0;
	e->Spawn_Read(P);
	if (requests::client_forward_spawn(e))
		++g_c.spawns_forwarded;
	else
	{
		++g_c.spawns_refused;
		if (g_log.allow())
			::Msg("[coop] client spawn of [%s] (parent %u) refused: world spawns are the host's job", section,
			    e->ID_Parent);
	}
	F_entity_Destroy(e);
	return true;
}

// R4 4, Ruling F2-12 (rules::client_echo): true = a request about `id` made now would be a reaction to a host
// broadcast, so it is not made (the caller drops the event and counts it). Asked right before each request, after the
// router's own blocks. While we apply the host's story only world objects are dropped: our own items (root: our actor;
// one we give away is still ours until the host moves it) go to the host as before, it checks them as any request.
// A host command's events never get here (filter_event passes them on first).
bool echo_of(u16 id)
{
	return rules::client_echo(story::applying(), entities::client_applying(), is_ours(id)) == rules::Echo::Drop;
}

bool on_take(u16 dest, u16 item, bool trade)
{
	CSE_Abstract* e = world::server_entity(item);
	if (!e)
		return false; // not part of the host world: a purely local object
	if (echo_of(item))
		return swallow(g_c.echo_dropped);
	requests::client_move(item, e->ID_Parent, dest, nullptr, trade ? requests::kMoveTrade : 0);
	++g_c.moves_forwarded;
	return true;
}

bool on_reject(u16 dest, u16 item, bool before_destroy, const Fvector* pos, bool trade)
{
	if (!world::server_entity(item))
		return false;
	if (before_destroy)
		return swallow(g_c.moves_blocked); // the GE_DESTROY that follows goes to the host
	if (echo_of(item))
		return swallow(g_c.echo_dropped);
	// A thrown missile leaves the grenade/bolt that held it: local and immediate (the throw
	// must not wait for the network); the host repeats it on its copy.
	CGameObject* go = world::object_here(item);
	if (go && smart_cast<CMissile*>(go) && smart_cast<CMissile*>(world::object_here(dest)) && is_ours(dest))
	{
		requests::client_move(item, dest, kNoId, pos, requests::kMoveLocal);
		++g_c.moves_forwarded;
		return false;
	}
	requests::client_move(item, dest, kNoId, pos, trade ? requests::kMoveTrade : 0);
	++g_c.moves_forwarded;
	return true;
}

bool on_destroy(u16 dest)
{
	CSE_Abstract* e = world::server_entity(dest);
	if (!e)
		return false; // not part of the host world
	if (smart_cast<CSE_ALifeCreatureAbstract*>(e))
		return swallow(g_c.destroys_blocked); // creatures live and die on the host
	if ((is_ours(dest) || e->ID_Parent == kNoId) && echo_of(dest))
		return swallow(g_c.echo_dropped); // one of the two requests below, about a world object
	if (is_ours(dest))
	{
		CGameObject* go = world::object_here(dest);
		requests::client_destroy(dest, go && smart_cast<CEatableItem*>(go));
		++g_c.destroys_forwarded;
		return true; // the host releases it, its EntityDestroy removes it here (R-6.4)
	}
	if (e->ID_Parent == kNoId)
	{
		// a free item, e.g. our thrown grenade or bolt: the host checks who held it last
		requests::client_destroy(dest, false);
		++g_c.destroys_forwarded;
		return true;
	}
	return swallow(g_c.destroys_blocked);
}

bool on_hit(NET_Packet& P, u16 dest, u16 type)
{
	SHit hit;
	hit.PACKET_TYPE = type;
	hit.DestID = dest;
	hit.Read_Packet_Cont(P);
	if (dest == kActor)
	{
		// Falls, anomalies, radiation, our own explosions: local. A hit from a host-driven
		// creature or another player's avatar arrives from the host as PlayerHit instead.
		CGameObject* who = world::object_here(hit.whoID);
		if (monster_fx::client_playing())
		{
			// Audit A5: a host monster's ability the host sent us plays here (a giant's kick): its strike lands now,
			// authorised, instead of coming back through the local server where the hook would refuse it
			requests::local_actor_hit(hit, who, world::object_here(hit.weaponID));
			return swallow(g_c.ability_hits);
		}
		if (who && who->ID() != kActor && sync::is_remote_driven(who))
			return swallow(g_c.hits_blocked);
		return false;
	}
	if (!world::server_entity(dest))
		return false; // purely local object
	// Only hits we caused are claims; anything else hitting a host object is the host's business.
	const bool ours = hit.whoID == kActor || is_ours(hit.whoID);
	if (!ours)
		return swallow(g_c.hits_blocked);
	if (echo_of(dest))
		return swallow(g_c.echo_dropped);
	requests::client_hit(dest, hit);
	++g_c.hits_forwarded;
	return true;
}

bool filter_event(NET_Packet& P)
{
	u16 msg;
	P.r_begin(msg);
	u32 time;
	u16 type, dest;
	P.r_u32(time);
	P.r_u16(type);
	P.r_u16(dest);

	if (type == GE_DIE && dest == kActor)
	{
		u16 killer = kNoId;
		P.r_u16(killer);
		requests::client_player_died(killer);
		return false; // our own death is ours; the host is told
	}
	// R4 4: no request from a reaction to a host broadcast (rules::client_echo). A host command (entities::ClientApply)
	// goes to the local server unchanged, as before: its events are the host's change itself. While we apply the
	// host's story (an addon's info callback), an event that would become a request about a world object is dropped
	// (echo_of): the object stays as the host has it, and the host runs that story with its own reactions. Our own
	// items still go to the host (Ruling F2-12). What the router blocks or keeps local stays so; GE_MONEY goes on.
	if (entities::client_applying())
		return false;
	// F3a: the objects of a map server's level are its own: their events run here as on the host, and what the world must know goes
	// up afterwards (the hooks below, coop_levels_xfer.cpp). Money stays the world server's.
	if (mode().leads_level() && type != GE_MONEY)
		return false;

	switch (type)
	{
	case GE_OWNERSHIP_TAKE:
	case GE_OWNERSHIP_TAKE_MP_FORCED:
	case GE_TRADE_BUY:
	{
		u16 item;
		P.r_u16(item);
		return on_take(dest, item, type == GE_TRADE_BUY);
	}
	case GE_OWNERSHIP_REJECT:
	case GE_TRADE_SELL:
	{
		u16 item;
		P.r_u16(item);
		const bool before_destroy = !P.r_eof() && P.r_u8() != 0;
		Fvector pos;
		const bool has_pos = !P.r_eof();
		if (has_pos)
			P.r_vec3(pos);
		return on_reject(dest, item, before_destroy, has_pos ? &pos : nullptr, type == GE_TRADE_SELL);
	}
	case GE_LAUNCH_ROCKET:
	{
		u16 item;
		P.r_u16(item);
		if (is_ours(dest) && world::server_entity(item))
		{
			if (echo_of(item))
				return swallow(g_c.echo_dropped);
			// W3a: the host launches its copy with our launch (it flies, detonates and is removed for everybody);
			// ours flies as a visual copy that never detonates here (WP7) and goes with the host's destroy.
			if (requests::client_launch(dest, item))
				++g_c.launches_forwarded;
			else
			{
				requests::client_move(item, dest, kNoId, nullptr, requests::kMoveLocal); // no rocket object here: the host drops its copy
				++g_c.launches_dropped;
			}
		}
		return false; // the launch is local and immediate
	}
	case GE_DESTROY:
	case GE_DESTROY_REJECT:
		return on_destroy(dest);
	case GE_HIT:
	case GE_HIT_STATISTIC:
		return on_hit(P, dest, type);
	case GE_DIE:
	case GE_ASSIGN_KILLER:
		if (dest == kActor || !world::server_entity(dest))
			return false;
		return swallow(g_c.deaths_blocked); // deaths of host creatures come as EntityDied
	case GE_MONEY:
		if (dest == kActor)
		{
			u32 money;
			P.r_u32(money);
			// A change of our money goes to the host as a ReqMoney with a cause, a reaction to the host's story too:
			// the host keeps the balance and bounds the change (F2 T1, protocol 7). A MoneyBalance applied here is a
			// host command (entities::ClientApply) and never gets this far.
			money::client_on_actor_money(money);
		}
		return false;
	case GE_INSTALL_UPGRADE:
		if (is_ours(dest) && P.r_pos < P.B.count)
		{
			if (echo_of(dest))
				return swallow(g_c.echo_dropped);
			requests::client_item_event(dest, type, P.B.data + P.r_pos, P.B.count - P.r_pos);
		}
		return false; // installed here, repeated on the host copy
	case GE_CHANGE_POS:
	{
		Fvector pos;
		P.r_vec3(pos);
		if (echo_of(dest))
			return false; // amends no drop request: it moves the object here, as without a drop in flight
		return requests::client_move_position(dest, pos); // drop_item_and_teleport: folded into the drop
	}
	case GE_TELEPORT_OBJECT:
	case GE_ADD_RESTRICTION:
	case GE_REMOVE_RESTRICTION:
	case GE_REMOVE_ALL_RESTRICTIONS:
		return is_mirrored_creature(dest) ? swallow(g_c.other_blocked) : false; // AI of host creatures
	case GEG_PLAYER_ATTACH_HOLDER:
	{
		// Client cars are kinematic copies driven by the decider's snapshots (WP7). F5-VEH-3: F at one asks the decider of his level
		// for a seat (VehicleReq); its VehicleSeat seats him in the copy (coop_vehicles_client.cpp).
		u16 holder = kNoId;
		P.r_u16(holder);
		CGameObject* car = world::object_here(holder);
		if (dest != kActor || !smart_cast<CCar*>(car))
			return false; // mounted guns and other holders stay local
		if (vehicles::client_on_use(car))
			return swallow(g_c.vehicles_asked);
		g_vehicle_note = true;
		return swallow(g_c.vehicles_blocked);
	}
	case GEG_PLAYER_DETACH_HOLDER:
	{
		// F5-VEH-3: F in the copy of a car asks its decider out; its VehicleSeat released says where he stands
		u16 holder = kNoId;
		P.r_u16(holder);
		CGameObject* car = world::object_here(holder);
		if (dest != kActor || !smart_cast<CCar*>(car))
			return false; // mounted guns and other holders stay local
		return vehicles::client_on_use(car) ? swallow(g_c.vehicles_asked) : false;
	}
	case GE_TRANSFER_AMMO: // multiplayer only: destroys an entity on the local server
	case GE_RESPAWN: // multiplayer phantoms
		return swallow(g_c.other_blocked);
	default:
		return false; // local presentation/state, see the decision table in the WP2 report
	}
}

bool filter_pack(NET_Packet& P)
{
	u16 msg;
	P.r_begin(msg);
	struct Sub
	{
		u32 offset, size;
	};
	xr_vector<Sub> keep;
	bool dropped = false;
	while (!P.r_eof())
	{
		const u32 size = P.r_u8();
		const u32 offset = P.r_pos;
		if (offset + size > P.B.count)
			break;
		NET_Packet sub;
		sub.B.count = size;
		CopyMemory(sub.B.data, P.B.data + offset, size);
		sub.r_pos = 0;
		P.r_pos = offset + size;
		if (filter_message(sub))
			dropped = true;
		else
			keep.push_back({offset, size});
	}
	if (!dropped)
		return false;
	if (keep.empty())
		return true;
	NET_Packet out;
	out.w_begin(M_EVENT_PACK);
	for (const Sub& s : keep)
	{
		out.w_u8(u8(s.size));
		out.w(P.B.data + s.offset, s.size);
	}
	P.B.count = out.B.count;
	CopyMemory(P.B.data, out.B.data, out.B.count);
	return false;
}

bool filter_message(NET_Packet& P)
{
	u16 type;
	P.r_begin(type);
	switch (type)
	{
	case M_SPAWN:
		P.r_pos = 0;
		return mode().leads_level() ? false : filter_spawn(P); // F3a: a map server spawns under its own ids (coop_levels_keeper.h)
	case M_EVENT:
		P.r_pos = 0;
		return filter_event(P);
	case M_EVENT_PACK:
		P.r_pos = 0;
		return filter_pack(P);
	case M_CHANGE_LEVEL:
		if (entities::client_applying())
			return false;
		join::client_request_level_change(P); // the host moves the whole group
		return swallow(g_c.level_changes);
	case M_SAVE_GAME:
	case M_LOAD_GAME:
	case M_RELOAD_GAME:
		if (entities::client_applying())
			return false;
		::Msg("! [coop] saving/loading is the host's job in a co-op session");
		return swallow(g_c.saves_blocked);
	default:
		return false; // updates, client ready, etc.: local
	}
}

// ---------------------------------------------------------------- client apply

enum class Step : u8
{
	Done,
	Wait,
	Fail
};

const char* entity_name(u16 id)
{
	CSE_Abstract* e = world::server_entity(id);
	return e ? e->name_replace() : "?";
}

bool may_evict(const CObject* copy);

// The game object under `id` (the item's or its new holder's) for a holder change, judged against this machine's entity of
// the id as a spawn's holder is (spawn_wait::parent_step_end).
spawn_wait::StepEnd step_end_of(u16 id)
{
	const CObject* o = Level().Objects.net_Find(id);
	CSE_Abstract* e = world::server_entity(id);
	const CSE_ALifeDynamicObject* d = smart_cast<CSE_ALifeDynamicObject*>(e);
	const spawn_wait::Holder here =
	    spawn_wait::holder_of(o != nullptr, o && o->getDestroy(), !o || !e || e->s_name == o->cNameSect());
	return spawn_wait::parent_step_end(join::world_is_mirror(), here,
	    here != spawn_wait::Holder::OtherKind || may_evict(o), d ? d->m_bOnline : e != nullptr);
}

// The holder change of `item` waits for a next frame because of the game object under `id`: one line when its wait begins.
Step parent_step_waits(u16 item, u16 id, u16 holder)
{
	const u32 frame = Device.dwFrame;
	const bool begins = g_parent_wait.waited(item, frame) == 0;
	g_parent_wait.wait(item, frame);
	if (!begins)
		return Step::Wait;
	++g_ic.parents_waited;
	if (g_spawn_wait_log.allow())
	{
		const CObject* o = Level().Objects.net_Find(id);
		const char* state = !o ? "is still to come" : o->getDestroy() ? "is on its way out" : "is a stale copy waiting to leave";
		::Msg("[coop] item %u [%s]: its move to %u waits for a next frame: the game object under %u [%s] %s (frame %u)",
		    join::to_host(item), entity_name(item), holder == kNoId ? kNoId : join::to_host(holder), join::to_host(id),
		    o ? o->cNameSect().c_str() : "none", state, frame);
	}
	return Step::Wait;
}

// One safe step towards "item is held by t.parent" on this machine (local ids). Online objects
// move through the normal ownership events (server entity + game object stay consistent),
// offline ones through ALife attach/detach. Never edits ID_Parent alone.
Step step_parent(u16 item, const ParentTarget& t)
{
	CSE_Abstract* e = world::server_entity(item);
	if (!e)
		return Step::Wait;
	if (e->ID_Parent == t.parent)
		return Step::Done;

	entities::ClientApply scope;
	CGameObject* go = world::object_here(item);
	if (go && !valid_go(item))
		return Step::Wait; // being removed here; EntityDestroy follows
	// The level's server takes a stale copy under an id for the entity that has the id now: while the object under the item's
	// id or its new holder's is a copy waiting to be evicted or on its way out, or that holder's own object is still to come,
	// the step waits, then moves the item into the entity's own object (spawn_wait::parent_step_end).
	const spawn_wait::StepEnd item_end = go ? step_end_of(item) : spawn_wait::StepEnd::Go;
	if (item_end == spawn_wait::StepEnd::Absent)
		go = nullptr; // a stale copy of an item that is offline here: the item has no game object here
	const spawn_wait::StepEnd target_end = go && t.parent != kNoId ? step_end_of(t.parent) : spawn_wait::StepEnd::Go;
	if (item_end == spawn_wait::StepEnd::Wait || target_end == spawn_wait::StepEnd::Wait)
		return parent_step_waits(item, item_end == spawn_wait::StepEnd::Wait ? item : t.parent, t.parent);
	if (g_parent_wait.size() != 0)
		g_parent_wait.done(item); // a later wait of the item counts from zero
	if (go)
	{
		// a stale copy of a holder that is offline here: the holder has no game object here
		CGameObject* target =
		    t.parent == kNoId || target_end == spawn_wait::StepEnd::Absent ? nullptr : valid_go(t.parent);
		const bool transfer = e->ID_Parent != kNoId && target != nullptr;
		if (e->ID_Parent != kNoId)
		{
			if (!valid_go(e->ID_Parent))
				return Step::Wait; // holder not in the level (yet): retry until the timeout
			inject_item_event(transfer ? GE_TRADE_SELL : GE_OWNERSHIP_REJECT, e->ID_Parent, item);
			if (e->ID_Parent != kNoId)
				return Step::Fail;
		}
		if (t.parent == kNoId)
		{
			if (t.exact_pos)
			{
				NET_Packet P; // after the reject in the same queue: the item has its physics shell by then
				CGameObject::u_EventGen(P, GE_CHANGE_POS, item);
				P.w_vec3(t.pos);
				CGameObject::u_EventSend(P);
			}
			return Step::Done;
		}
		if (target)
		{
			if (t.parent == kActor)
				items::client_before_take(item); // before our take callbacks change it (GAMMA pins a looted gun)
			inject_item_event(transfer ? GE_TRADE_BUY : GE_OWNERSHIP_TAKE, t.parent, item);
			return e->ID_Parent == t.parent ? Step::Done : Step::Fail;
		}
		// the new holder is offline here: take the item offline first, attach next step
		CSE_ALifeDynamicObject* d = smart_cast<CSE_ALifeDynamicObject*>(e);
		if (!d || !ai().alife().objects().object(item, true))
			return Step::Fail;
		if (d->m_bOnline)
			alife_rw().switch_offline(d);
		return Step::Wait; // its game object goes away, then the offline branch attaches it
	}

	CSE_ALifeDynamicObject* d = ai().alife().objects().object(item, true);
	CSE_ALifeInventoryItem* ii = smart_cast<CSE_ALifeInventoryItem*>(d);
	if (!d || !ii)
		return Step::Fail; // a non-ALife object without a game object
	if (d->m_bOnline)
		return Step::Wait; // its game object is being created or destroyed
	if (d->ID_Parent != kNoId)
	{
		CSE_ALifeDynamicObject* holder = ai().alife().objects().object(d->ID_Parent, true);
		if (!holder || std::find(holder->children.begin(), holder->children.end(), item) == holder->children.end())
			return Step::Fail;
		alife_rw().graph().detach(*holder, ii, holder->m_tGraphID, true, true);
	}
	if (t.parent == kNoId)
	{
		d->o_Position = t.pos;
		if (t.online)
			alife_rw().switch_online(d);
		return Step::Done;
	}
	CSE_ALifeDynamicObject* holder = ai().alife().objects().object(t.parent, true);
	if (!holder)
		return Step::Wait;
	if (holder->m_bOnline)
	{
		// the holder is online here: bring the item online free, take it with an event next step
		d->o_Position = holder->o_Position;
		alife_rw().switch_online(d);
		return Step::Wait;
	}
	alife_rw().graph().attach(*holder, ii, d->m_tGraphID, true, true);
	return Step::Done;
}

void client_step_parents()
{
	if (!g_pGameLevel || !ai().get_alife() || g_parent_targets.empty())
		return;
	const u64 now = mgr().now_ms();
	for (auto it = g_parent_targets.begin(); it != g_parent_targets.end();)
	{
		const u16 item = it->first;
		ParentTarget& t = it->second;
		const Step s = step_parent(item, t);
		if (s != Step::Done)
		{
			if (s == Step::Fail && !t.failed)
			{
				t.failed = true;
				++g_c.parent_failed;
				// The holder's spawn may still be on its way. Only a present item that times out is an error.
				::Msg("[coop] item %u [%s]: holder %u not applied yet; retrying", join::to_host(item),
				    entity_name(item), t.parent == kNoId ? kNoId : join::to_host(t.parent));
			}
			if (!t.dump_asked && !world::server_entity(item) && now - t.since > kDumpAfterMs)
			{
				Writer w(4);
				w.u16(join::to_host(item));
				net::client_send(Msg::StateDumpRequest, w); // P3: find it first (host resends it)
				t.dump_asked = true;
			}
			if (now - t.since <= (t.extended ? kExtendMs : kPendingTimeoutMs))
			{
				++it;
				continue;
			}
			if (!t.extended)
			{
				// D5: the item or its holder is not where it should be here. Both are asked for (the answer is a no-op for
				// what is fine), and the host's word gets another chance before the roster has to find it.
				t.extended = true;
				t.since = now;
				for (const u16 id : {item, t.parent})
				{
					if (id == kNoId)
						continue;
					Writer w(4);
					w.u16(join::to_host(id));
					// Default Spawn|Died cannot repair an existing item's wrong holder. Spawn only for what is missing here: its answer
					// is the whole subtree (R32 W5.1; a client's own character would come back with all he carries: verify-D finding 2)
					w.u8(reconcile::stalled_ask(world::server_entity(id) != nullptr));
					net::client_send(Msg::StateDumpRequest, w);
				}
				++it;
				continue;
			}
			++g_c.parent_timeouts;
			const bool item_here = world::server_entity(item) != nullptr;
			::Msg("%s[coop] item %u [%s]: could not move it to %u in time", item_here ? "! " : "",
			    join::to_host(item), entity_name(item), t.parent == kNoId ? kNoId : join::to_host(t.parent));
			// RL-UGYE-3WGE: no entity here but a game object under the id - one that outlived its entity. It writes no
			// update any more (client_export_allowed), and an entity the host sends for the id gets its own object.
			if (!item_here)
				if (CGameObject* go = world::object_here(item))
					::Msg("! [coop] item %u: a game object [%s] stands here without its entity; it no longer speaks for the id",
					    join::to_host(item), go->cNameSect().c_str());
		}
		else
			++g_c.parent_applied;
		it = g_parent_targets.erase(it);
	}
}

death_order::Action step_death(u16 id, DeathPending& d, u32 epoch)
{
	CSE_Abstract* e = world::server_entity(id);
	const bool same_record = !d.record || (e == d.record && e->s_name == d.section);
	CGameObject* go = e ? world::object_here(id) : nullptr;
	const bool body_here = go && go->cNameSect() == e->s_name;
	// Process_spawn registers the entity before queuing M_SPAWN. Registration stays visible while the packet is
	// in the level's event queues or the prefetch worker's private batch. An offline ALife record is not registered here.
	const bool spawn_pending = e && !body_here && Level().Server && Level().Server->ID_to_entity(id) == e;
	using death_order::Action;
	const Action action = death_order::decide(d.epoch == epoch, same_record, e != nullptr, body_here, spawn_pending);
	if (action == Action::WaitForBody && !d.record)
	{
		d.record = e;
		d.section = e->s_name;
	}
	if (action != Action::ApplyToRecord && action != Action::ApplyToBody)
		return action;
	entities::ClientApply scope;
	if (action == Action::ApplyToBody)
		remote::on_host_death(go, d.killer); // WP1: GE_DIE through the local server, then Die()
	else if (CSE_ALifeCreatureAbstract* c = smart_cast<CSE_ALifeCreatureAbstract*>(e))
	{
		// offline here: it comes online dead
		if (c->g_Alive())
			c->set_health(0.f);
		c->set_killer_id(d.killer);
	}
	++g_c.deaths_applied;
	return action;
}

void client_step_deaths()
{
	if (!g_pGameLevel || !ai().get_alife() || g_death_targets.empty())
		return;
	const u64 now = mgr().now_ms();
	const u32 epoch = mgr().session().world_epoch();
	using death_order::Action;
	for (auto it = g_death_targets.begin(); it != g_death_targets.end();)
	{
		const Action action = step_death(it->first, it->second, epoch);
		if (action == Action::Discard || action == Action::ApplyToBody || action == Action::ApplyToRecord)
			it = g_death_targets.erase(it);
		else if (action == Action::WaitForRecord && now - it->second.since > kPendingTimeoutMs)
		{
			// D2: the only word of this death, and its object never came: a living puppet would stand over a corpse. The
			// host is asked for the creature (the answer tells its death too); the roster sees what is still wrong.
			++g_c.deaths_expired;
			if (g_death_asked.insert(it->first).second)
			{
				::Msg("! [coop] death of %u came before its object and waited in vain: asked again", join::to_host(it->first));
				Writer w(4);
				w.u16(join::to_host(it->first));
				net::client_send(Msg::StateDumpRequest, w);
			}
			it = g_death_targets.erase(it);
		}
		else
			++it;
	}
}

void client_on_entity_parent(PeerId, Reader& r)
{
	if (dropped_before_live(Msg::EntityParent, g_c.dropped_before_live))
		return;
	const u16 item = join::to_local(r.u16());
	const u16 old_h = r.u16();
	const u16 new_h = r.u16();
	ParentTarget t;
	t.online = r.boolean();
	t.pos = get_vec(r);
	t.exact_pos = (r.u8() & 1) != 0;
	if (!r.ok() || item == kNoId)
		return;
	(void)old_h;
	t.parent = new_h == kNoId ? kNoId : join::to_local(new_h);
	t.since = mgr().now_ms();
	// A repair reply can repeat the same desired holder. Keep its original retry
	// budget; otherwise every reply restarts the timeout and requests repeat forever.
	const auto pending = g_parent_targets.find(item);
	if (pending != g_parent_targets.end() && pending->second.parent == t.parent)
	{
		t.since = pending->second.since;
		t.dump_asked = pending->second.dump_asked;
		t.extended = pending->second.extended;
		t.failed = pending->second.failed;
	}
	entities::client_on_holder_changed(item, t.parent, t.online); // a dropped item stays online here
	g_parent_targets[item] = t; // latest wins (state, not events: P5)
	client_step_parents();
}

void client_on_entity_died(PeerId, Reader& r)
{
	if (dropped_before_live(Msg::EntityDied, g_c.dropped_before_live))
		return;
	const u16 victim = join::to_local(r.u16());
	const u16 killer_h = r.u16();
	if (!r.ok() || victim == kNoId || victim == kActor)
		return;
	client_apply_death(victim, killer_h == kNoId ? kNoId : join::to_local(killer_h));
}

// Protocol 17: a host creature took a new visual. The motion ids of its snapshots belong to that model, so the puppet
// changes the way the host's Lua changed it (GE_CHANGE_VISUAL to our server, ChangeVisual: bones, damage, animations).
void client_on_entity_visual(PeerId, Reader& r)
{
	if (dropped_before_live(Msg::EntityVisual, g_c.dropped_before_live))
		return;
	EntityVisualMsg m;
	if (!m.read(r))
		return;
	const u16 id = join::to_local(m.object);
	if (id == kActor || id == kNoId)
		return;
	if (CGameObject* obj = world::object_here(id))
	{
		if (!remote::is_puppet_type(obj) || world::is_player_character(obj))
			return; // players' characters change with PlayerEquip
		entities::ClientApply scope;
		obj->lua_game_object()->set_visual_name(m.visual.c_str(), false);
		++g_c.visuals_applied;
		return;
	}
	// Offline here: the server entity brings the new model to the game object when it comes online.
	if (CSE_Abstract* e = world::server_entity(id))
		if (CSE_Visual* visual = e->visual())
			if (!world::is_player_character(e))
			{
				visual->set_visual(m.visual.c_str());
				++g_c.visuals_offline;
			}
}

// EntityLocal op 2 (W3a): the host launched a player's rocket. Our copy, still in that player's launcher
// here, flies the same way through the engine's own launch event. It never detonates here: the host's
// explosion (WP7) and its destroy (op 1) follow.
void client_launch_copy(u16 rocket, Reader& r)
{
	const u16 launcher = join::to_local(r.u16());
	const Fvector pos = get_vec(r);
	Fvector dir = get_vec(r);
	const Fvector vel = get_vec(r);
	const Fvector ang = get_vec(r);
	if (!r.ok() || !_valid(pos) || !_valid(dir) || !_valid(vel) || !_valid(ang) || dir.magnitude() < EPS_L)
		return;
	CCustomRocket* rocket_go = smart_cast<CCustomRocket*>(valid_go(rocket));
	CGameObject* launcher_go = valid_go(launcher);
	CSE_Abstract* e = Level().Server->ID_to_entity(rocket);
	if (!rocket_go || !launcher_go || !e || e->ID_Parent != launcher || rocket_go->H_Parent() != launcher_go)
	{
		++g_c.launches_missed; // not in that launcher here: EntityParent frees it, the explosion still plays
		return;
	}
	dir.normalize();
	Fmatrix xf;
	xf.identity();
	xf.k.set(dir);
	Fvector::generate_orthonormal_basis(xf.k, xf.j, xf.i);
	xf.c.set(pos);
	rocket_go->SetLaunchParams(xf, vel, ang);
	entities::ClientApply scope;
	NET_Packet P; // as the weapons do after LaunchRocket: the launcher detaches it with bLaunch = true
	CGameObject::u_EventGen(P, GE_LAUNCH_ROCKET, launcher);
	P.w_u16(rocket);
	CGameObject::u_EventSend(P);
	++g_c.launches_applied;
}

void client_on_entity_local(PeerId, Reader& r)
{
	if (dropped_before_live(Msg::EntityLocal, g_c.dropped_before_live))
		return;
	const u8 op = r.u8();
	const u16 id = join::to_local(r.u16());
	if (!r.ok() || !g_pGameLevel || !Level().Server)
		return;
	if (op == 2)
		return client_launch_copy(id, r);
	if (op == 1)
	{
		client_forget(id);
		CGameObject* go = world::object_here(id);
		if (!go)
			return; // never had it, or already gone
		entities::ClientApply scope;
		NET_Packet P;
		CGameObject::u_EventGen(P, GE_DESTROY, id);
		CGameObject::u_EventSend(P);
		++g_c.local_destroys;
		return;
	}
	if (op != 0)
		return; // unknown op
	const u16 parent_h = r.u16();
	const u16 size = r.u16();
	NET_Packet spawn;
	if (size > sizeof(spawn.B.data) || !r.bytes(spawn.B.data, size))
		return;
	spawn.B.count = size;
	const u16 parent = parent_h == kNoId ? kNoId : join::to_local(parent_h);
	if (Level().Server->ID_to_entity(id))
		return; // already here (P6: a repeat is harmless)
	if (!Level().Server->IsFreeID(id))
	{
		// F2 T12b (R2 minor "ID already used"): our generator has it taken without a server entity (an offline ALife
		// object, a leased id of ours): Process_spawn would assert on it
		++g_c.local_errors;
		::Msg("! [coop] local entity %u [?] skipped: its id is taken here", join::to_host(id));
		return;
	}
	if (parent != kNoId && !Level().Server->ID_to_entity(parent))
		return; // its holder is not online here; it is a transient child, nothing to keep
	u16 type;
	spawn.r_begin(type);
	string256 section;
	spawn.r_stringZ_s(section);
	if (type != M_SPAWN)
		return;
	CSE_Abstract* e = F_entity_Create(section);
	if (!e)
		return;
	spawn.r_pos = 0;
	e->Spawn_Read(spawn);
	e->ID = id;
	e->ID_Parent = parent;
	e->ID_Phantom = kNoId;
	e->RespawnTime = 0;
	NET_Packet P;
	e->Spawn_Write(P, TRUE);
	F_entity_Destroy(e);
	{
		entities::ClientApply scope;
		Level().Send(P, net_flags(TRUE));
	}
	CSE_Abstract* got = Level().Server->ID_to_entity(id);
	if (!got || xr_strcmp(got->s_name, section))
	{
		++g_c.local_errors;
		::Msg("! [coop] local entity %u [%s] could not get its id here", join::to_host(id), section);
		return;
	}
	++g_c.local_spawns;
}

// PlayerDied: client -> host (own death), host -> clients (relay).
void on_player_died(PeerId from, Reader& r)
{
	u16 character = r.u16();
	const u16 killer = r.u16();
	if (!r.ok())
		return;
	if (mode().decides_here())
	{
		character = join::proxy_of_peer(from);
		if (character == kNoId || sync::host_peer_joining(from))
			return;
		const PeerInfo* p = mgr().session().peer(from);
		::Msg("[coop] player '%s' died (killer %u)", p ? p->nick.c_str() : "?", killer);
		Writer w(8);
		w.u16(character);
		w.u16(killer);
		net::host_broadcast(Msg::PlayerDied, w, Lane::Reliable, from);
		++g_c.player_deaths;
		return;
	}
	// The avatar's death pose is the players module's job; here it is only made visible (P9).
	::Msg("[coop] player character %u died (killer %u)", character, killer);
	++g_c.player_deaths;
}

// ---------------------------------------------------------------- host relay

// Level-change review: what the hooks recorded while the world was not up (a load records the parent changes of the whole
// new population) belongs to a world that is gone or still being built; every client rejoins from the new world's save,
// and an id of the old world names another object in the new one.
void host_discard()
{
	xrCriticalSectionGuard guard(g_lock);
	g_parent_changes.clear();
	g_drop_positions.clear();
	g_deaths.clear();
	g_local_destroyed.clear();
	g_visuals.clear();
}

// Protocol 17: the model a host creature took (Lua set_visual_name); a player's character has its own (PlayerEquip).
void host_send_visual(u16 id)
{
	CGameObject* obj = world::object_here(id);
	if (!obj || !remote::is_puppet_type(obj) || world::is_player_character(obj))
		return;
	EntityVisualMsg m;
	m.object = id;
	m.visual = obj->cNameVisual().c_str();
	if (!m.valid())
		return;
	Writer w(m.visual.size() + 8);
	m.write(w);
	net::host_broadcast(Msg::EntityVisual, w);
	++g_c.visuals_sent;
}

// Forward a change under the report's EchoOf. The reporting level already has it, so delivery skips its players
// (passes_to in srv/coop_srv_mode.cpp) and its map server (reconcile::echo_reaches).
void relay(Msg type, const Writer& w, u16 echo)
{
	levels::with_echo(echo, [&] { net::host_broadcast(type, w); });
}

void host_flush()
{
	PROF_EVENT("coop/coop_events/host_flush");
	{
		xrCriticalSectionGuard guard(g_lock);
		if (g_parent_changes.empty() && g_drop_positions.empty() && g_deaths.empty() && g_local_destroyed.empty() &&
		    g_visuals.empty())
			return; // the idle frame: no containers made and freed
	}
	xr_map<u16, ParentChange> changes;
	xr_map<u16, Fvector> drops;
	xr_vector<Death> deaths;
	xr_vector<u16> destroyed;
	xr_set<u16> visuals;
	{
		xrCriticalSectionGuard guard(g_lock);
		changes.swap(g_parent_changes);
		drops.swap(g_drop_positions);
		deaths.swap(g_deaths);
		destroyed.swap(g_local_destroyed);
		visuals.swap(g_visuals);
	}
	for (u16 id : visuals)
		host_send_visual(id); // the snapshots already carry the new model's motion ids (coop_entities)
	for (const auto& c : changes)
	{
		CSE_Abstract* e = world::server_entity(c.first);
		if (!e)
			continue; // destroyed meanwhile: EntityDestroy/EntityLocal tells the clients
		const u16 now = e->ID_Parent;
		if (now == c.second.old_parent)
			continue; // back where it was
		Fvector pos = e->o_Position;
		auto exact = now == kNoId ? drops.find(c.first) : drops.end();
		if (exact != drops.end())
			pos = exact->second;
		else if (now == kNoId)
			if (CSE_Abstract* holder = world::server_entity(c.second.old_parent))
				pos = holder->o_Position;
		const CSE_ALifeObject* ao = smart_cast<const CSE_ALifeObject*>(e);
		Writer w(24);
		w.u16(c.first);
		w.u16(c.second.old_parent);
		w.u16(now);
		w.boolean(ao ? ao->m_bOnline : true);
		put_vec(w, pos);
		w.u8(exact != drops.end() ? 1 : 0);
		relay(Msg::EntityParent, w, c.second.echo);
		++g_c.parent_sent;
	}
	for (const Death& d : deaths)
	{
		Writer w(8);
		w.u16(d.victim);
		w.u16(d.killer);
		if (d.victim == kActor)
		{
			relay(Msg::PlayerDied, w, d.echo); // the host player
			++g_c.player_deaths;
		}
		else if (!world::is_player_proxy(d.victim))
		{
			relay(Msg::EntityDied, w, d.echo);
			++g_c.deaths_sent;
		}
	}
	for (u16 id : destroyed)
	{
		Writer w(4);
		w.u8(1);
		w.u16(id);
		net::host_broadcast(Msg::EntityLocal, w);
		++g_c.local_destroy_sent;
	}
}
} // namespace

// ---------------------------------------------------------------- API

bool dropped_before_live(Msg type, u64& dropped)
{
	if (!rules::live_only(type) || mgr().is_live_client())
		return false;
	++dropped;
	return true;
}

u16 root_of(u16 id)
{
	u16 cur = id;
	for (int depth = 0; depth < 8 && cur != kNoId; ++depth)
	{
		CSE_Abstract* e = world::server_entity(cur);
		if (!e)
			return depth == 0 ? kNoId : cur;
		if (e->ID_Parent == kNoId)
			return cur;
		cur = e->ID_Parent;
	}
	return cur;
}

void install_server(Session& s) { s.on(Msg::PlayerDied, &on_player_died); }

void install_client(Endpoint& e)
{
	// Client handlers drop these world messages until we are live (R2 I2, before_live).
	e.on(Msg::EntityParent, [](PeerId from, Reader& r) {
		if (mgr().active() && !mode().decides_world())
			client_on_entity_parent(from, r);
	});
	e.on(Msg::EntityDied, [](PeerId from, Reader& r) {
		if (mgr().active() && !mode().decides_world())
			client_on_entity_died(from, r);
	});
	e.on(Msg::EntityLocal, [](PeerId from, Reader& r) {
		if (mgr().active() && !mode().decides_world())
			client_on_entity_local(from, r);
	});
	e.on(Msg::EntityVisual, [](PeerId from, Reader& r) {
		if (mgr().active() && !mode().decides_world())
			client_on_entity_visual(from, r);
	});
	e.on(Msg::PlayerDied, &on_player_died);
}

// RL-UGYE-3WGE: the objects whose update did not fit their entity here, asked for once (the host's word on them).
static void client_ask_resync()
{
	xr_vector<u16> ids;
	{
		xrCriticalSectionGuard guard(g_lock);
		ids.swap(g_update_resync);
	}
	for (const u16 id : ids)
	{
		Writer w(4);
		w.u16(join::to_host(id));
		net::client_send(Msg::StateDumpRequest, w);
	}
}

void reset()
{
	xrCriticalSectionGuard guard(g_lock);
	g_parent_changes.clear();
	g_deaths.clear();
	g_local_destroyed.clear();
	g_local_relayed.clear();
	g_last_holder.clear();
	g_drop_positions.clear();
	g_visuals.clear();
	g_parent_targets.clear();
	g_death_targets.clear();
	g_death_asked.clear();
	g_log = lua_errors::LogBudget{kLogBurst};
	g_vehicle_note = false;
	g_update_resync.clear();
	g_spawn_once.reset();
	g_export_once.reset();
	g_update_once.reset();
	g_spawn_wait.reset();
	g_event_wait.reset();
	g_parent_wait.reset();
	g_spawn_wait_log = lua_errors::LogBudget{kLogBurst};
}

void frame()
{
	PROF_EVENT("coop/coop_events/frame");
	if (mode().decides_here())
	{
		if (world_up())
			host_flush();
		else
			host_discard();
	}
	if (mgr().is_live_client() && world_up())
	{
		client_step_parents();
		client_step_deaths();
		client_ask_resync();
		if (g_vehicle_note)
		{
			g_vehicle_note = false;
			hud_text::say("st_coop_f5_vehicles_refused", "Cannot get into the vehicle now");
		}
	}
}

void print_status()
{
	if (mode().decides_here())
	{
		::Msg("[coop]   events out: %llu parent changes, %llu deaths, %llu player deaths, local %llu spawns / %llu "
		      "destroys (%u relayed alive), %llu player rocket launches, %llu creature visuals",
		    g_c.parent_sent, g_c.deaths_sent, g_c.player_deaths, g_c.local_spawn_sent, g_c.local_destroy_sent,
		    (u32)g_local_relayed.size(), g_c.launches_relayed, g_c.visuals_sent);
		return;
	}
	::Msg("[coop]   rockets: %llu own launches sent to the host (%llu dropped without a rocket object), %llu "
	      "launches of other players copied / %llu missed",
	    g_c.launches_forwarded, g_c.launches_dropped, g_c.launches_applied, g_c.launches_missed);
	::Msg("[coop]   router: spawns %llu fwd / %llu refused, destroys %llu fwd / %llu blocked, moves %llu fwd / %llu "
	      "blocked, hits %llu fwd / %llu blocked (+%llu direct on actor, %llu monster ability strikes taken), deaths blocked %llu, other blocked %llu, "
	      "level exits %llu, save/load blocked %llu, vehicles refused %llu / asked %llu",
	    g_c.spawns_forwarded, g_c.spawns_refused, g_c.destroys_forwarded, g_c.destroys_blocked, g_c.moves_forwarded,
	    g_c.moves_blocked, g_c.hits_forwarded, g_c.hits_blocked, g_c.actor_hits_blocked, g_c.ability_hits, g_c.deaths_blocked,
	    g_c.other_blocked, g_c.level_changes, g_c.saves_blocked, g_c.vehicles_blocked, g_c.vehicles_asked);
	::Msg("[coop]   events in: parents %llu applied / %llu failed / %llu timed out (%u pending), deaths %llu (%u "
	      "pending, %llu expired), local %llu spawns / %llu destroys / %llu errors, creature visuals %llu online / %llu offline",
	    g_c.parent_applied, g_c.parent_failed, g_c.parent_timeouts, (u32)g_parent_targets.size(), g_c.deaths_applied,
	    (u32)g_death_targets.size(), g_c.deaths_expired, g_c.local_spawns, g_c.local_destroys, g_c.local_errors, g_c.visuals_applied,
	    g_c.visuals_offline);
	::Msg("[coop]   echo dropped: %llu spawns / world-object requests made in reaction to the host's story (R4 4); "
	      "%llu world messages (parents, deaths, local entities) dropped before live (R2 I2)",
	    g_c.echo_dropped, g_c.dropped_before_live);
	::Msg("[coop]   one id, one object: spawns not made %llu stale / %llu of a reused id / %llu duplicate, updates held "
	      "back %llu unregistered / %llu of another kind, update reads skipped %llu",
	    g_ic.spawns_stale, g_ic.spawns_other_kind, g_ic.spawns_duplicate, g_ic.exports_unregistered,
	    g_ic.exports_other_kind, g_ic.updates_skipped);
	::Msg("[coop]   spawns that waited for the object holding their id: %llu waits, %llu made after waiting, %llu not "
	      "made after %u frames, %u id(s) with a wait on record (TZ P104); %llu stale copies taken out of the level with "
	      "%llu object(s), %llu left free (their entities live on); %llu ownership events held for a next frame; %llu holder "
	      "changes from the decider waited for a game object in their way",
	    g_ic.spawns_waited, g_ic.spawns_made_after_wait, g_ic.spawns_gave_up, spawn_wait::kMaxWaitFrames,
	    (u32)g_spawn_wait.size(), g_ic.stale_copies_removed, g_ic.stale_objects_removed, g_ic.stale_objects_kept,
	    g_ic.events_held, g_ic.parents_waited);
}

bool client_filter(NET_Packet& P)
{
	if (!mgr().active() || mode().decides_world() || !router_on())
		return false;
	const u32 saved = P.r_pos;
	const bool swallowed = filter_message(P);
	P.r_pos = saved;
	return swallowed;
}

namespace
{
// Live 2026-11-07: every hit on the own actor goes into the journal of a transition (falls, who hit him, dropped hits).
bool note_actor_hit(const CActor* actor, const SHit* hit, bool blocked)
{
	join::arrival_hit(actor, hit, blocked);
	return blocked;
}

bool actor_hit_blocked(const CActor* actor, const SHit* hit)
{
	if (survival::ignores_hits()) return true;
	if (mode().decides_here())
		return requests::host_actor_hit_dropped(actor, hit); // friendly fire covers other players' explosions
	if (!hit || !mgr().active() || !router_on() || entities::client_applying() ||
	    monster_fx::client_playing())
		return false; // audit A5: a host monster's ability played here on the host's word hurts us directly
	const CGameObject* who = hit->who ? smart_cast<const CGameObject*>(hit->who) : nullptr;
	if (!who || who == actor || !sync::is_remote_driven(who))
		return false;
	++g_c.actor_hits_blocked; // the host sends this damage as PlayerHit
	return true;
}
} // namespace

bool client_block_actor_hit(const CActor* actor, const SHit* hit)
{
	if (coop::hold_loading_screen()) return note_actor_hit(actor, hit, true); // F3a T8 R1: nobody is hurt behind a held loading screen (a session never pauses)
	return note_actor_hit(actor, hit, actor_hit_blocked(actor, hit));
}

void host_on_parent_changed(u16 item, u16 old_parent, u16 new_parent)
{
	if (LevelSide* side = mode().level())
		side->level_entity_up(EntityUp::Parent, item, new_parent);
	if (!entities::host_records())
		return;
	u16 holder = kNoId;
	if (old_parent != kNoId)
	{
		const u16 root = root_of(old_parent);
		if (root == kActor || world::is_player_proxy(root))
			holder = root;
	}
	const u16 echo = levels::echo_now(); // R32 W3: the level whose report is applied now (none: a change of this process's own)
	xrCriticalSectionGuard guard(g_lock);
	const auto known = g_parent_changes.find(item);
	if (known == g_parent_changes.end())
		g_parent_changes.emplace(item, ParentChange{old_parent, echo}); // keeps the first old parent of this frame
	else
		known->second.echo = reconcile::merged_echo(known->second.echo, echo);
	if (new_parent != kNoId)
		g_last_holder.erase(item);
	else if (holder != kNoId)
		g_last_holder[item] = holder;
}

void host_on_death(u16 victim, u16 killer)
{
	if (LevelSide* side = mode().level())
		side->level_entity_up(EntityUp::Died, victim, killer);
	if (!entities::host_records())
		return;
	const u16 echo = levels::echo_now(); // R32 W3: as a holder change's
	xrCriticalSectionGuard guard(g_lock);
	g_deaths.push_back(Death{victim, killer, echo});
}

void host_send_parent(PeerId to, CSE_Abstract* e)
{
	if (!e)
		return;
	const CSE_ALifeObject* ao = smart_cast<const CSE_ALifeObject*>(e);
	Writer w(24);
	w.u16(e->ID);
	w.u16(e->ID_Parent); // read and ignored: the holder before the change means nothing in a repair
	w.u16(e->ID_Parent);
	w.boolean(ao ? ao->m_bOnline : true);
	put_vec(w, e->o_Position);
	w.u8(e->ID_Parent == kNoId ? 1 : 0); // free: at this position, not at the hand of the holder it has on the client
	net::host_send(to, Msg::EntityParent, w);
}

void host_send_death(PeerId to, CSE_Abstract* e)
{
	CSE_ALifeCreatureAbstract* c = smart_cast<CSE_ALifeCreatureAbstract*>(e);
	if (!c)
		return;
	CEntityAlive* body = smart_cast<CEntityAlive*>(world::object_here(e->ID));
	if (body ? !!body->g_Alive() : c->g_Alive())
		return;
	Writer w(8);
	w.u16(e->ID);
	w.u16(c->get_killer_id());
	net::host_send(to, Msg::EntityDied, w);
}

bool client_parent_pending(u16 item) { return g_parent_targets.count(item) != 0; }

void client_apply_death(u16 victim, u16 local_killer)
{
	DeathPending d;
	d.killer = local_killer;
	d.epoch = mgr().session().world_epoch();
	d.since = mgr().now_ms();
	const auto pending = g_death_targets.find(victim);
	if (pending == g_death_targets.end() || pending->second.epoch != d.epoch)
	{
		g_death_targets[victim] = d;
	}
	client_step_deaths();
}

void client_forget(u16 local_id)
{
	g_parent_targets.erase(local_id);
	g_death_targets.erase(local_id);
	g_death_asked.erase(local_id);
}

void host_on_visual(u16 id)
{
	if (!mode().decides_here() || id == kActor)
		return;
	xrCriticalSectionGuard guard(g_lock);
	g_visuals.insert(id);
}

void host_on_destroy(const CSE_Abstract* entity)
{
	if (!entity)
		return;
	// A local GE_DESTROY also runs when a mirrored record is replaced before its body appears.
	g_death_targets.erase(entity->ID);
	g_death_asked.erase(entity->ID);
	if (!mode().decides_here())
		return;
	xrCriticalSectionGuard guard(g_lock);
	g_last_holder.erase(entity->ID);
	if (g_local_relayed.erase(entity->ID))
		g_local_destroyed.push_back(entity->ID);
}

void host_relay_local_spawn(CSE_Abstract* entity)
{
	if (!entity || !mode().decides_here())
		return;
	NET_Packet spawn;
	entity->Spawn_Write(spawn, FALSE);
	Writer w(spawn.B.count + 16);
	w.u8(0);
	w.u16(entity->ID);
	w.u16(entity->ID_Parent);
	w.u16(u16(spawn.B.count));
	w.bytes(spawn.B.data, spawn.B.count);
	net::host_broadcast(Msg::EntityLocal, w);
	{
		xrCriticalSectionGuard guard(g_lock);
		g_local_relayed.insert(entity->ID);
	}
	++g_c.local_spawn_sent;
}

CSE_Abstract* relayed_spawn(CSE_Abstract* created)
{
	if (!created || !ai().get_alife())
		return created;
	const bool registered = ai().alife().objects().object(created->ID, true) != nullptr;
	const bool held_by_player = world::is_player_character(world::server_entity(root_of(created->ID_Parent)));
	if (spawn::relays_as_local(mgr().active(), mode().decides_here(), registered, held_by_player))
		host_relay_local_spawn(created);
	return created;
}

void host_set_drop_position(u16 item, const Fvector& pos)
{
	xrCriticalSectionGuard guard(g_lock);
	g_drop_positions[item] = pos;
}

void host_relay_launch(u16 rocket, u16 launcher, const Fvector& pos, const Fvector& dir, const Fvector& vel,
    const Fvector& angular_vel, PeerId requester)
{
	if (!mode().decides_here())
		return;
	Writer w(64);
	w.u8(2);
	w.u16(rocket);
	w.u16(launcher);
	put_vec(w, pos);
	put_vec(w, dir);
	put_vec(w, vel);
	put_vec(w, angular_vel);
	// Same reliable lane as the EntityParent of this launch, which goes out later in frame(): the copies
	// launch before the parent change reaches them (else they would drop inert from the launcher).
	net::host_broadcast(Msg::EntityLocal, w, Lane::Reliable, requester);
	++g_c.launches_relayed;
}

bool client_refuse_vehicle(CGameObject* holder)
{
	if (!holder || !is_mirror() || !router_on() || entities::client_applying() || !smart_cast<CCar*>(holder))
		return false;
	// F2 T12: the call gate decides and logs (world); round 1: refused while the host's story is applied too, as before T12 (an
	// engine apply scope returned above)
	callgate::Args args;
	args.runs_while_applying = false;
	// F5-VEH-3: an ltx override lets the script seat him: the same request as F, to the decider of his level; the stock attach never
	// runs on the copy
	if (callgate::client_gate("game_object:attach_vehicle", holder, args) == calls::Gate::Run && vehicles::client_request_enter(holder))
	{
		++g_c.vehicles_asked;
		return true;
	}
	g_vehicle_note = true; // the HUD note goes out from frame()
	++g_c.vehicles_blocked;
	return true;
}

u16 host_last_holder(u16 item)
{
	xrCriticalSectionGuard guard(g_lock);
	auto it = g_last_holder.find(item);
	return it == g_last_holder.end() ? kNoId : it->second;
}

// ---------------------------------------------------------------- one id, one object on a mirror (RL-UGYE-3WGE)

namespace
{
// The player's own character never leaves by the stale-copy rule, nor what carries it.
bool may_evict(const CObject* copy)
{
	const CGameObject* go = smart_cast<const CGameObject*>(copy);
	if (!go || world::is_player_character(go))
		return false;
	for (const CObject* o = Level().CurrentEntity(); o; o = o->H_Parent())
		if (o == copy)
			return false;
	return true;
}

// What an eviction did: game objects destroyed (the copy among them) and children only taken out of it
struct Evicted
{
	u32 destroyed = 0, kept = 0;
};

// A stale copy (spawn_wait::Holder::OtherKind) leaves this level only: the level's server has no entity of it (the entity
// under its id is another one now), so nothing goes to that server, where a GE_DESTROY would take the new entity. The events
// run here at once, in the stock destroy order (spawn_wait::eviction_plan), so the spawn that met the copy and any later
// spawn of this frame held by it find it on its way out. A child whose entity the server still has (its section, online)
// under a holder that is not destroyed here is only dropped: no spawn of it would come again.
Evicted client_evict_stale(CObject& copy)
{
	spawn_wait::HeldList held;
	spawn_wait::LiveList live;
	CObjectList& objects = Level().Objects;
	for (u32 i = 0, n = objects.o_count(); i < n; ++i)
	{
		const CObject* o = objects.o_get_by_iterator(i);
		if (!o || !o->H_Parent())
			continue;
		const u16 id = u16(o->ID());
		held.emplace_back(id, u16(o->H_Parent()->ID()));
		CSE_Abstract* e = Level().Server->ID_to_entity(id);
		const CSE_ALifeDynamicObject* d = smart_cast<CSE_ALifeDynamicObject*>(e);
		if (e && e->s_name == o->cNameSect() && (!d || d->m_bOnline))
			live.emplace_back(id, e->ID_Parent);
	}
	const CObject* holder = copy.H_Parent();
	const std::vector<spawn_wait::EvictStep> plan =
	    spawn_wait::eviction_plan(u16(copy.ID()), holder ? u16(holder->ID()) : spawn_wait::kNoHolder, held, live);
	entities::ClientApply scope; // what the level's objects do about it is no request to anybody
	Evicted done;
	for (const spawn_wait::EvictStep& s : plan)
	{
		if (s.holder != spawn_wait::kNoHolder)
		{
			NET_Packet reject;
			reject.write_start();
			reject.read_start();
			reject.w_u16(s.id);
			if (s.destroy)
				reject.w_u8(1); // just before its destroy: no physics shell; one that stays is dropped as usual
			Level().cl_Process_Event(s.holder, GE_OWNERSHIP_REJECT, reject);
		}
		if (!s.destroy)
		{
			++done.kept;
			continue;
		}
		NET_Packet destroy;
		destroy.write_start();
		destroy.read_start();
		Level().cl_Process_Event(s.id, GE_DESTROY, destroy);
		++done.destroyed;
	}
	return done;
}
} // namespace

SpawnGate client_spawn_gate(const CSE_Abstract* spawn)
{
	if (!spawn || spawn->ID == kNoId || !g_pGameLevel || !Level().Server || !join::world_is_mirror())
		return SpawnGate::Make;
	const u16 id = spawn->ID;
	CSE_Abstract* e = Level().Server->ID_to_entity(id);
	CObject* live = Level().Objects.net_Find(id);
	const bool live_same_kind = live && !live->getDestroy() && live->cNameSect() == spawn->s_name;
	const identity::Spawn v = identity::spawn_verdict(true, e != nullptr, e && e->s_name == spawn->s_name, live_same_kind);
	// TZ P104 (Dev 64 crash, xrCoop/coop_spawn_wait_rules.h): the stock net_Spawn refuses a spawn while ANY object holds the
	// id, and its soft fail runs the net_Destroy chain of a half-made object. An object marked by GE_DESTROY stays under its
	// id until the destroy queue: the spawn waits for it, and a held item for its holder's dying object. A staying object of
	// another section than the entity here under the id (the spawn's own, or its holder's) is a copy whose destroy never
	// came: after spawn_wait::kEvictAfterFrames frames of waiting it leaves this level (client_evict_stale) and the spawn
	// waits for it in the same way.
	const spawn_wait::Holder self =
	    spawn_wait::holder_of(live != nullptr, live && live->getDestroy(), live && live->cNameSect() == spawn->s_name);
	CObject* holder = spawn->ID_Parent == kNoId ? nullptr : Level().Objects.net_Find(spawn->ID_Parent);
	const CSE_Abstract* holder_e = holder ? Level().Server->ID_to_entity(spawn->ID_Parent) : nullptr;
	const spawn_wait::Holder held_by = spawn_wait::holder_of(
	    holder != nullptr, holder && holder->getDestroy(), !holder_e || holder_e->s_name == holder->cNameSect());
	const bool evictable = (self != spawn_wait::Holder::OtherKind || may_evict(live)) &&
	    (held_by != spawn_wait::Holder::OtherKind || may_evict(holder));
	const u32 waited = g_spawn_wait.waited(id, Device.dwFrame);
	// for the log lines: the object in the way (the one under its own id, else its holder's)
	const bool own_id_held = self != spawn_wait::Holder::None;
	const CObject* in_way = own_id_held ? live : holder;
	const char* in_way_sect = in_way ? in_way->cNameSect().c_str() : "none";
	const char* in_way_state = in_way && in_way->getDestroy() ? "on its way out" : "staying, a stale copy";
	switch (spawn_wait::decide(true, v, self, held_by, evictable, waited))
	{
	case spawn_wait::Verdict::Make:
		g_spawn_wait.done(id);
		if (waited)
		{
			++g_ic.spawns_made_after_wait;
			if (g_spawn_wait_log.allow())
				::Msg("[coop] game object %u [%s] made after waiting %u frame(s) for the object that held its id",
				    join::to_host(id), spawn->s_name.c_str(), waited);
		}
		return SpawnGate::Make;
	case spawn_wait::Verdict::Wait:
		g_spawn_wait.wait(id, Device.dwFrame);
		++g_ic.spawns_waited;
		if (!waited && g_spawn_wait_log.allow())
			::Msg("[coop] game object %u [%s] waits for a next frame: %s is still held by [%s], %s (frame %u)",
			    join::to_host(id), spawn->s_name.c_str(), own_id_held ? "its id" : "its holder's id", in_way_sect,
			    in_way_state, Device.dwFrame);
		return SpawnGate::Wait;
	case spawn_wait::Verdict::Evict:
	{
		const bool own_stale = self == spawn_wait::Holder::OtherKind;
		const CObject* copy = own_stale ? live : holder; // the one the log line names
		const shared_str copy_sect = copy->cNameSect();
		Evicted removed;
		for (CObject* stale : {own_stale ? live : nullptr, held_by == spawn_wait::Holder::OtherKind ? holder : nullptr})
		{
			if (!stale)
				continue;
			const Evicted one = client_evict_stale(*stale);
			removed.destroyed += one.destroyed;
			removed.kept += one.kept;
			++g_ic.stale_copies_removed;
		}
		g_ic.stale_objects_removed += removed.destroyed;
		g_ic.stale_objects_kept += removed.kept;
		g_spawn_wait.wait(id, Device.dwFrame);
		++g_ic.spawns_waited;
		if (g_spawn_wait_log.allow())
			::Msg("! [coop] game object %u [%s] waits: %s was held by [%s], a stale copy with no entity here; it leaves this "
			      "level with what it held (%u object(s); %u left free here, their entities live on; after %u frame(s), "
			      "frame %u)",
			    join::to_host(id), spawn->s_name.c_str(), own_stale ? "its id" : "its holder's id", copy_sect.c_str(),
			    removed.destroyed, removed.kept, waited, Device.dwFrame);
		return SpawnGate::Wait;
	}
	case spawn_wait::Verdict::GiveUp:
		g_spawn_wait.done(id);
		++g_ic.spawns_gave_up;
		if (g_spawn_wait_log.allow())
			::Msg("! [coop] game object %u [%s] not made: %s was still held by [%s], %s, after %u frames", join::to_host(id),
			    spawn->s_name.c_str(), own_id_held ? "its id" : "its holder's id", in_way_sect, in_way_state, waited);
		return SpawnGate::Refuse;
	case spawn_wait::Verdict::Refuse:
		g_spawn_wait.done(id);
		break;
	}
	const char* why = "?";
	switch (v)
	{
	case identity::Spawn::Stale:
		++g_ic.spawns_stale;
		why = "its entity is gone here (the spawn outlived its destroy)";
		break;
	case identity::Spawn::OtherKind:
		++g_ic.spawns_other_kind;
		why = "the id belongs to another entity here now";
		break;
	case identity::Spawn::Duplicate:
		++g_ic.spawns_duplicate;
		why = "a live object of it holds the id already";
		break;
	default: break;
	}
	// A stale or repeated spawn is the guard at work (80 "error" reports in three days, 2026-11-12): a plain line. Only an id
	// that belongs to another entity now keeps the mark: that one would have ended in the FATAL.
	if (g_spawn_once.first(id))
		::Msg("%s[coop] game object %u [%s] not made: %s (entity here: [%s])", v == identity::Spawn::OtherKind ? "! " : "",
		    join::to_host(id), spawn->s_name.c_str(), why, e ? e->s_name.c_str() : "none");
	return SpawnGate::Refuse;
}

namespace
{
spawn_wait::EventKind event_kind(u16 type)
{
	switch (type)
	{
	case GE_OWNERSHIP_TAKE:
	case GE_OWNERSHIP_TAKE_MP_FORCED:
	case GE_TRADE_BUY:
		return spawn_wait::EventKind::HandOver;
	case GE_OWNERSHIP_REJECT:
	case GE_TRADE_SELL:
		return spawn_wait::EventKind::TakeOut;
	default:
		return spawn_wait::EventKind::Other;
	}
}
} // namespace

bool client_hold_event(u16 dest, u16 type)
{
	const spawn_wait::EventKind kind = event_kind(type);
	if (kind == spawn_wait::EventKind::Other || !g_pGameLevel || !Level().Server || !join::world_is_mirror())
		return false;
	// The id's game object judged as for a spawn's holder: on its way out, or a stale copy of another section than the
	// server's entity under the id (the hand-over is that entity's, whose object waits for the copy to leave). No object
	// while the server has the entity registered: its M_SPAWN is in the level's queues or the prefetch queue.
	const CObject* o = Level().Objects.net_Find(dest);
	const CSE_Abstract* e = Level().Server->ID_to_entity(dest);
	const spawn_wait::Holder held_by =
	    spawn_wait::holder_of(o != nullptr, o && o->getDestroy(), !o || !e || e->s_name == o->cNameSect());
	const u32 frame = Device.dwFrame;
	const u32 waited = g_event_wait.waited(dest, frame);
	if (!spawn_wait::event_waits(true, kind, held_by, held_by != spawn_wait::Holder::OtherKind || may_evict(o),
	        g_event_wait.waits_in(dest, frame), waited, !o && e != nullptr))
	{
		if (kind == spawn_wait::EventKind::HandOver && g_event_wait.size() != 0)
			g_event_wait.done(dest); // it ran: a later hold of the id counts from zero
		return false;
	}
	if (kind == spawn_wait::EventKind::HandOver)
		g_event_wait.wait(dest, frame);
	++g_ic.events_held;
	if (!waited && g_spawn_wait_log.allow())
	{
		// held with no object only while the entity is registered (event_waits)
		const char* state =
		    !o ? "still to come" : held_by == spawn_wait::Holder::Leaving ? "on its way out" : "a stale copy waiting to leave";
		::Msg("[coop] ownership event %u to game object %u [%s] runs at a next frame: that object is %s (frame %u)",
		    u32(type), join::to_host(dest), o ? o->cNameSect().c_str() : e->s_name.c_str(), state, frame);
	}
	return true;
}

bool client_export_allowed(CObject* obj)
{
	if (!obj || !g_pGameLevel || !Level().Server || !join::world_is_mirror())
		return true;
	const u16 id = u16(obj->ID());
	CSE_Abstract* e = Level().Server->ID_to_entity(id);
	const identity::Export v = identity::export_verdict(true, Level().Objects.net_Find(id) == obj, e != nullptr,
	    e && e->s_name == obj->cNameSect());
	if (v == identity::Export::Send)
		return true;
	if (v == identity::Export::NotRegistered)
		++g_ic.exports_unregistered;
	else
		++g_ic.exports_other_kind;
	if (g_export_once.first(id))
		::Msg("! [coop] game object %u [%s] writes no update: %s (entity here: [%s])", join::to_host(id),
		    obj->cNameSect().c_str(),
		    v == identity::Export::NotRegistered ? "another object is the level's one for its id" :
		                                           "the entity under its id is of another kind",
		    e ? e->s_name.c_str() : "none");
	return false;
}

bool client_update_mismatch(CSE_Abstract* e, u32 read, u32 size)
{
	if (!e || identity::update_verdict(join::world_is_mirror(), read, size) != identity::Update::Skip)
		return false;
	++g_ic.updates_skipped;
	if (g_update_once.first(e->ID))
	{
		const CObject* go = g_pGameLevel ? Level().Objects.net_Find(e->ID) : nullptr;
		::Msg("! [coop] update of %u: its entity [%s] read %u bytes of %u (the level's object here: [%s]); skipped, the "
		      "host is asked for it",
		    join::to_host(e->ID), e->s_name.c_str(), read, size, go ? go->cNameSect().c_str() : "none");
		xrCriticalSectionGuard guard(g_lock);
		g_update_resync.push_back(e->ID);
	}
	return true;
}
} // namespace events
} // namespace coop
