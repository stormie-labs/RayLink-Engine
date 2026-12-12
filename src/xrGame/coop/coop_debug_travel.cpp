#include "stdafx.h"
#include "pch_script.h"
#include "coop_debug_travel.h"
#include "coop_debug.h"
#include "coop_join.h"
#include "coop_survival.h"
#include "coop_manager.h"
#include "coop_lua.h"
#include "coop_ground.h"
#include "xrCoop/coop_mode.h"
#include "xrCoop/coop_debug_landing.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "game_graph.h"
#include "xrServer_Objects_ALife.h"
#include "clsid_game.h"
#include "Level.h"
#include "Actor.h"

namespace coop::debug::destinations
{
namespace
{
constexpr int kMaxLandmarks = 512; // per map; never return a truncated list
constexpr float kCoordLimit = 100000.f;
constexpr float kArrivalRadius = 12.f; // includes a party's spacing at a shared drop
landing::Ticket pending;
Fvector anchor;

const char* map_of(const CGameGraph& graph, GameGraph::_GRAPH_ID vertex)
{
	if (!graph.valid_vertex_id(vertex))
	{
		return nullptr;
	}
	return graph.header().level(graph.vertex(vertex)->level_id()).name().c_str();
}

void set_point(lua_State* L, const Fvector& v)
{
	lua_api::set_num(L, "x", v.x);
	lua_api::set_num(L, "y", v.y);
	lua_api::set_num(L, "z", v.z);
}

// Read the world's own offline ALife entities. Level changers contribute their
// arrival side, away from the trigger volume on the opposite map. Object ids
// never come from the player, who receives only a choice key and a label.
int l_landmarks(lua_State* L)
{
	if (!mgr().active() || !mode().decides_world() || !on() || !ai().get_alife() || !ai().get_game_graph() ||
	    lua_type(L, 1) != LUA_TSTRING)
	{
		return 0;
	}
	size_t size = 0;
	const char* map = lua_tolstring(L, 1, &size);
	if (!size || size > 64 || size != std::strlen(map))
	{
		return 0;
	}
	const CGameGraph& graph = ai().game_graph();
	int count = 0;
	lua_createtable(L, 32, 0);
	for (const auto& pair : ai().alife().objects().objects())
	{
		CSE_ALifeDynamicObject* e = pair.second;
		if (!e || e->ID_Parent != kNoId)
		{
			continue;
		}
		const bool smart = e->cast_smart_zone() != nullptr;
		const bool camp = e->m_tClassID == CLSID_Z_CAMPFIRE;
		const auto* exit = e->m_tClassID == CLSID_LEVEL_CHANGER ? smart_cast<CSE_ALifeLevelChanger*>(e) : nullptr;
		if (!smart && !camp && !exit)
		{
			continue;
		}
		const auto vertex = exit ? exit->m_tNextGraphID : e->m_tGraphID;
		const Fvector& at = exit ? exit->m_tNextPosition : e->o_Position;
		const char* level = map_of(graph, vertex);
		if (!level || xr_strcmp(level, map) || !_valid(at))
		{
			continue;
		}
		if (count >= kMaxLandmarks)
		{
			lua_pop(L, 1);
			lua_pushnil(L);
			lua_pushliteral(L, "cap");
			return 2;
		}
		lua_createtable(L, 0, 9);
		lua_api::set_str(L, "kind", exit ? "exit" : (camp ? "camp" : "smart"));
		lua_api::set_str(L, "name", e->name_replace());
		lua_api::set_num(L, "id", e->ID);
		lua_api::set_num(L, "spawn", e->m_tSpawnID);
		lua_api::set_num(L, "gv", vertex);
		if (exit)
		{
			lua_api::set_str(L, "from", map_of(graph, e->m_tGraphID));
		}
		set_point(L, at);
		lua_rawseti(L, -2, ++count);
	}
	return 1;
}

// Do not rely on a level vertex alone: a wall, a prop, a player or a
// different storey may stand between the AI plane and the top of the actor.
bool standing_room(const arrival::Point& at, u32 vertex)
{
	if (!ai().level_graph().is_accessible(vertex))
	{
		return false;
	}
	constexpr float footProbe = 0.6f;
	constexpr float floorTolerance = 0.3f;
	constexpr float radius = 0.36f;
	constexpr float height = 1.85f;
	auto& space = Level().ObjectSpace;
	Fvector feet = {at.x, at.y, at.z};
	Fvector probe = feet;
	probe.y += footProbe;
	collide::rq_result hit;
	if (!space.RayPick(probe, Fvector().set(0.f, -1.f, 0.f), footProbe + arrival::kLift + floorTolerance,
	        collide::rqtStatic, hit, nullptr) || hit.range < footProbe)
	{
		return false;
	}
	CDB::COLLIDER box;
	box.box_options(CDB::OPT_FULL_TEST | CDB::OPT_ONLYFIRST);
	box.box_query(space.GetStaticModel(), Fvector().set(at.x, at.y + height * 0.5f, at.z),
	    Fvector().set(radius, height * 0.5f, radius));
	if (box.r_count() != 0)
	{
		return false;
	}
	constexpr float offsets[][2] = {{0.f, 0.f}, {radius, 0.f}, {-radius, 0.f}, {0.f, radius}, {0.f, -radius}};
	for (const auto& d : offsets)
	{
		const Fvector from = {feet.x + d[0], feet.y, feet.z + d[1]};
		if (space.RayTest(from, Fvector().set(0.f, 1.f, 0.f), height, collide::rqtObject, nullptr, g_actor))
		{
			return false;
		}
	}
	return true;
}

bool read_target(lua_State* L, arrival::Point& at)
{
	double x, y, z;
	if (!lua_api::arg_number_in(L, 1, -kCoordLimit, kCoordLimit, x) ||
	    !lua_api::arg_number_in(L, 2, -kCoordLimit, kCoordLimit, y) ||
	    !lua_api::arg_number_in(L, 3, -kCoordLimit, kCoordLimit, z))
	{
		return false;
	}
	at = {float(x), float(y), float(z)};
	return true;
}

bool player_ready()
{
	return mgr().active() && mode().actor_is_player() && on() && g_pGameLevel && ai().get_level_graph() &&
	    g_actor && g_actor->g_Alive() && !g_actor->Holder() && survival::life_of(0) == survival::Life::Alive;
}

// Safe coordinates only. The existing Lua order moves the owner's actor.
int l_safe_point(lua_State* L)
{
	arrival::Point at, result;
	if (!player_ready() || !read_target(L, at) ||
	    !landing::find(at, lua_toboolean(L, 4) != 0, &ground::under, &standing_room, result))
	{
		return 0;
	}
	lua_pushnumber(L, result.x);
	lua_pushnumber(L, result.y);
	lua_pushnumber(L, result.z);
	return 3;
}

int l_landing_busy(lua_State* L)
{
	lua_pushboolean(L, pending.busy(mgr().now_ms()) || join::transition_busy());
	return 1;
}

// The regular level change takes the party to a game-graph vertex. The
// individual point is checked on the loaded map, never against the source map.
int l_stage_landing(lua_State* L)
{
	arrival::Point target;
	u32 gv = 0;
	if (!player_ready() || !ai().get_game_graph() || !read_target(L, target) ||
	    !lua_api::arg_whole_u32(L, 5, 0xfffe, gv) || !ai().game_graph().valid_vertex_id(gv))
	{
		return 0;
	}
	const auto* vertex = ai().game_graph().vertex(gv);
	if (vertex->level_id() == ai().level_graph().level_id() || !_valid(vertex->level_point()) ||
	    vertex->level_vertex_id() == u32(-1))
	{
		return 0;
	}
	if (join::transition_busy() || !pending.arm(vertex->level_id(), target, lua_toboolean(L, 4) != 0, mgr().now_ms()))
	{
		return 0;
	}
	anchor = vertex->level_point();
	lua_pushboolean(L, 1);
	return 1;
}

int l_take_landing(lua_State* L)
{
	if (!pending.armed() || !player_ready())
	{
		return 0;
	}
	arrival::Point at;
	bool camp = false;
	const bool close = g_actor->Position().distance_to_sqr(anchor) <= kArrivalRadius * kArrivalRadius;
	if (!pending.take(ai().level_graph().level_id(), close, mgr().now_ms(), at, camp))
	{
		lua_pushboolean(L, 0);
		return 1;
	}
	lua_pushnumber(L, at.x);
	lua_pushnumber(L, at.y);
	lua_pushnumber(L, at.z);
	lua_pushboolean(L, camp);
	return 4;
}

int l_cancel_landing(lua_State*)
{
	cancel();
	return 0;
}
} // namespace

void cancel() { pending = landing::Ticket{}; }

void register_lua(lua_State* L)
{
	static const luaL_Reg fns[] = {
	    {"landmarks", &l_landmarks},
	    {"safe_point", &l_safe_point},
	    {"landing_busy", &l_landing_busy},
	    {"stage_landing", &l_stage_landing},
	    {"take_landing", &l_take_landing},
	    {"cancel_landing", &l_cancel_landing},
	    {nullptr, nullptr},
	};
	lua_api::fill(L, "debug", fns);
}
} // namespace coop::debug::destinations
