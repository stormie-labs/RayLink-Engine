// Сервер: только сервер мира и серверы карт (docs/MODES.md)
// Anomaly Coop: Lua bindings for the Server layer and the compatible coop and coop.levels keys.
// Server scripts use srv.* for role checks and level machinery:
//   srv.is_dedicated()          this process was started with -coop_dedicated: the world server, from its start
//   srv.dedicated_new_world()   that world server makes a new world
//   srv.is_map_server()         this process is a map server (-coop_mapserver), in its session
//   srv.is_world_server()       this process is the world server (-coop_dedicated) and decides the world of its session; a co-op host
//                               decides its world too (its roles hold WorldServer) and is answered false
//   srv.split()                 the session is the server's: its players stand on different maps
//   srv.kill_record(id, killer) the world server kills a record whose body stands nowhere (l_kill_record below)
//   srv.journal_done(origin, seq, answer)  a map server records a numbered op's answer with its effect (l_journal_done below)
// coop.is_world_server() also answers true for an active co-op host. coop.is_map_server() asks whether this client
// leads its current level. Both keep their own predicates for scripts that use the compatibility keys.
// Plain C functions avoid luabind overload errors, which are fatal in this engine.
// The Lua state gets these tables through Layer::register_lua after the Core registers coop and coop.levels.
#include "stdafx.h"
#include "pch_script.h"
#include "coop/coop_join.h"
#include "coop/coop_manager.h"
#include "coop/coop_net.h"
#include "coop/srv/coop_dedicated.h"
#include "coop/srv/coop_levels_alife.h" // levels::journal_done
#include "coop/srv/coop_mapserver.h"
#include "coop/srv/coop_srv_layer.h"
#include "coop/coop_levels.h"
#include "coop/coop_events.h"
#include "coop/coop_world.h"
#include "coop/coop_lua.h" // lua_api: the registrar, the argument readers
#include "xrCoop/coop_mode.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "xrServer_Objects_ALife_Monsters.h"

#include <vector>

namespace coop
{
namespace srv
{
namespace
{
int l_is_dedicated(lua_State* L)
{
	lua_pushboolean(L, dedicated::on());
	return 1;
}
int l_dedicated_new_world(lua_State* L)
{
	lua_pushboolean(L, dedicated::new_world());
	return 1;
}
int l_is_map_server(lua_State* L)
{
	lua_pushboolean(L, is_map_server());
	return 1;
}
int l_is_world_server(lua_State* L)
{
	lua_pushboolean(L, dedicated::on() && is_world_server());
	return 1;
}
int l_split(lua_State* L)
{
	lua_pushboolean(L, levels::split());
	return 1;
}

using lua_api::arg_whole_u32;
using levels::BodyFacts;
using levels::body_facts;
using levels::holder_of;
using levels::host_body_stays;
using levels::kRecallPinMaxMs;
using levels::kRecallPinMs;
using levels::level_of_player;
using levels::logic_bytes;
using levels::logic_looking;
using levels::logic_put;
using levels::on_host_level;
using levels::recall;
using levels::squads_at;
namespace wire = levels::wire;

int l_compat_is_world_server(lua_State* L)
{
	lua_pushboolean(L, mgr().active() && mode().decides_world());
	return 1;
}

int l_compat_is_map_server(lua_State* L)
{
	lua_pushboolean(L, net::client() && mode().leads_level());
	return 1;
}

// coop.levels.squads_at(bridge) -> the host's process: the ids of the squads that map server holds
int l_squads_at(lua_State* L)
{
	u32 bridge = 0;
	lua_newtable(L);
	if (arg_whole_u32(L, 1, double(0xffff), bridge))
	{
		int n = 0;
		for (const u16 id : squads_at(PeerId(bridge)))
		{
			lua_pushnumber(L, lua_Number(id));
			lua_rawseti(L, -2, ++n);
		}
	}
	return 1;
}

// coop.levels.logic_put(bytes), coop.levels.logic_bytes(): coop_levels_brain.logic_of and logic_in, the engine between them
int l_logic_put(lua_State* L)
{
	size_t size = 0;
	const char* bytes = lua_tolstring(L, 1, &size);
	logic_put(bytes ? bytes : "", bytes ? size : 0);
	return 0;
}
int l_logic_bytes(lua_State* L)
{
	const std::string& bytes = logic_bytes();
	lua_pushlstring(L, bytes.data(), bytes.size());
	return 1;
}
// coop.levels.map_servers() -> the host's process: { { bridge = peer, level = id }, ... }, those that are connected
int l_map_servers(lua_State* L)
{
	lua_newtable(L);
	int n = 0;
	if (mgr().is_host())
		for (const PeerId bridge : mapserver::host_bridges())
		{
			lua_newtable(L);
			lua_pushnumber(L, lua_Number(bridge));
			lua_setfield(L, -2, "bridge");
			lua_pushnumber(L, lua_Number(mapserver::level_of_bridge(bridge)));
			lua_setfield(L, -2, "level");
			lua_rawseti(L, -2, ++n);
		}
	return 1;
}
// coop.levels.bridge_of_player(peer) -> the host's process: the bridge of the map server he stands under, nil on the host's level
int l_bridge_of_player(lua_State* L)
{
	u32 peer = 0;
	const PeerId bridge = arg_whole_u32(L, 1, double(kMaxPeerSlots - 1), peer) && mgr().is_host() && !on_host_level(PeerId(peer)) ?
	    mapserver::bridge_of(level_of_player(PeerId(peer))) :
	    kInvalidPeer;
	if (bridge == kInvalidPeer)
		lua_pushnil(L);
	else
		lua_pushnumber(L, lua_Number(bridge));
	return 1;
}
// coop.levels.talking(peer) -> the host's process: he holds a talk lock on a map server's level, as that server last said of his body
// (LevelBodyFacts); false on the host's level, and when it has said nothing for a while
// coop.levels.talk_partner(peer) -> the host's process: the id of the NPC he talks to there (the world server's numbering), as that
// server last said (LevelBodyFacts.partner); nil when he talks to nobody there, or it has said nothing for a while
int push_talk(lua_State* L, bool partner)
{
	u32 peer = 0;
	BodyFacts facts;
	const bool told = arg_whole_u32(L, 1, double(kMaxPeerSlots - 1), peer) && mgr().is_host() && body_facts(join::proxy_of_peer(PeerId(peer)), facts);
	if (!partner)
		lua_pushboolean(L, told && facts.talking);
	else if (told && facts.talking && facts.partner != wire::kNoObject)
		lua_pushnumber(L, lua_Number(facts.partner));
	else
		lua_pushnil(L);
	return 1;
}
int l_talking(lua_State* L) { return push_talk(L, false); }
int l_talk_partner(lua_State* L) { return push_talk(L, true); }
// coop.levels.body_stays(id): this object dies on the host now and its body stands on a map server: no release of it
int l_body_stays(lua_State* L)
{
	lua_pushboolean(L, host_body_stays(u16(lua_tonumber(L, 1))));
	return 1;
}

// coop.levels.holder_of(id) -> the host's process: the bridge of the map server that holds the object or its squad, nil when none does
int l_holder_of(lua_State* L)
{
	u32 id = 0;
	const PeerId bridge = arg_whole_u32(L, 1, double(0xfffe), id) ? holder_of(u16(id)) : kInvalidPeer;
	if (bridge == kInvalidPeer)
		lua_pushnil(L);
	else
		lua_pushnumber(L, lua_Number(bridge));
	return 1;
}
// coop.levels.recall(squad id[, ms]) -> a map server: the world server recalled the squad (its Lua checked who said so): offline now and
// home, pinned for ms (kRecallPinMs by default, at most kRecallPinMaxMs), 0 lifts the pin; false anywhere else
int l_recall(lua_State* L)
{
	u32 id = 0, ms = kRecallPinMs;
	const bool args = arg_whole_u32(L, 1, double(0xfffe), id) && (lua_isnoneornil(L, 2) || arg_whole_u32(L, 2, double(kRecallPinMaxMs), ms));
	lua_pushboolean(L, args && recall(u16(id), ms));
	return 1;
}
int l_logic_look(lua_State* L)
{
	lua_pushboolean(L, logic_looking());
	return 1;
}

// srv.kill_record(id, killer) -> bool. The world server kills a record whose body stands nowhere
// (scripts\coop_srv_quests_far.script: an order "kill" carried out on the record, its map server gone or silent) the way it applies a
// death a map server reports (coop_levels_alife.cpp, the journal's Died entry): levels::host_apply_death (health 0, alife().on_death,
// the tasks' relay), then events::host_on_death, so the players and the map servers hear of it. Never CALifeCombatManager::kill_entity:
// it detaches the inventory, which the stock does not do for a stalker or a monster, and its R_ASSERT(children.empty()) stopped the
// world server on a corpse with the quest item inside. The body keeps what it holds. killer: an id, anything else is nobody (0xffff).
// true: the record was a living creature and is dead now. Only the world server kills: in a co-op process, in single player, on a map
// server and on a player's machine nothing changes and the answer is false. A player's character dies on his own map, never here.
CSE_ALifeCreatureAbstract* living_record(u16 id)
{
	if (id == coop::kNoId || !world_up())
		return nullptr;
	CSE_ALifeCreatureAbstract* c = smart_cast<CSE_ALifeCreatureAbstract*>(ai().alife().objects().object(id, true));
	return c && c->g_Alive() && !world::is_player_character(c) ? c : nullptr;
}

int l_kill_record(lua_State* L)
{
	u16 victim = coop::kNoId, killer = coop::kNoId; // anything but an object id is nobody
	lua_api::arg_object_id(L, 1, victim);
	lua_api::arg_object_id(L, 2, killer);
	bool dead = false;
	if (dedicated::on() && is_world_server() && living_record(victim))
	{
		levels::host_apply_death(victim, killer, std::vector<u8>());
		events::host_on_death(victim, killer);
		dead = !living_record(victim);
	}
	lua_pushboolean(L, dead);
	return 1;
}

// srv.journal_done(origin, seq, answer) -> bool. A map server's numbered op that consumes or pays
// (scripts\coop_ops_done.script record -> coop_mode.op_done -> coop_srv_mode.script op_done) ran here with `answer` (coop_main.encode of
// the executor's answer): a Done entry of its level journal, after the facts of the op's effect, in the same batch (levels::journal_done,
// srv/coop_levels_xfer.cpp). The world keeps it for the level and hands it to the level's next map server. origin: the character's world
// id; seq: the op's sequence (from 1). true: queued. false, nothing recorded, and the ledger keeps the answer in this process only: on any
// other process (the world server's ledger is its own save; a co-op process and a player's machine have no journal), for arguments that
// are no op's number or no string, an answer over journal::done::kMaxAnswer bytes, and when the journal does not take it (its holder of
// this world not made yet, the hand-over over).
int l_journal_done(lua_State* L)
{
	u32 origin = 0, seq = 0;
	size_t len = 0;
	const char* answer = lua_type(L, 3) == LUA_TSTRING ? lua_tolstring(L, 3, &len) : nullptr;
	const bool queued = answer && lua_api::arg_whole_u32(L, 1, double(0xffffffffu), origin) &&
	    lua_api::arg_whole_u32(L, 2, double(0xffffffffu), seq) && is_map_server() &&
	    levels::journal_done(origin, seq, std::string(answer, len));
	lua_pushboolean(L, queued);
	return 1;
}
} // namespace

void register_lua(lua_State* L)
{
	static const luaL_Reg fns[] = {
		{"is_dedicated", &l_is_dedicated},
		{"dedicated_new_world", &l_dedicated_new_world},
		{"is_map_server", &l_is_map_server},
		{"is_world_server", &l_is_world_server},
		{"split", &l_split},
		{"kill_record", &l_kill_record},
		{"journal_done", &l_journal_done},
		{"map_servers", &l_map_servers},
		{"bridge_of_player", &l_bridge_of_player},
		{"holder_of", &l_holder_of},
		{"recall", &l_recall},
		{"body_stays", &l_body_stays},
		{"squads_at", &l_squads_at},
		{"logic_put", &l_logic_put},
		{"logic_bytes", &l_logic_bytes},
		{"logic_look", &l_logic_look},
		{"talking", &l_talking},
		{"talk_partner", &l_talk_partner},
		{nullptr, nullptr},
	};
	static const luaL_Reg coop_compat[] = {
		{"is_world_server", &l_compat_is_world_server},
		{"is_dedicated", &l_is_dedicated},
		{"dedicated_new_world", &l_dedicated_new_world},
		{"is_map_server", &l_compat_is_map_server},
		{nullptr, nullptr},
	};
	static const luaL_Reg levels_compat[] = {
		{"split", &l_split},
		{"map_servers", &l_map_servers},
		{"bridge_of_player", &l_bridge_of_player},
		{"holder_of", &l_holder_of},
		{"recall", &l_recall},
		{"body_stays", &l_body_stays},
		{"squads_at", &l_squads_at},
		{"logic_put", &l_logic_put},
		{"logic_bytes", &l_logic_bytes},
		{"logic_look", &l_logic_look},
		{"talking", &l_talking},
		{"talk_partner", &l_talk_partner},
		{nullptr, nullptr},
	};
	lua_api::fill_global(L, "srv", fns);
	lua_api::fill(L, nullptr, coop_compat);
	lua_api::fill(L, "levels", levels_compat);
}
} // namespace srv
} // namespace coop
