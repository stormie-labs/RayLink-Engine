// The current player's inventory ids and server names in m_all order. Output arrays retain their Lua capacity.
#pragma once
#include "Actor.h"
#include "Level.h"
#include "inventory.h"
#include "inventory_item.h"
#include "ai_space.h"
#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "coop_lua.h"
#include "xrCoop/coop_mode.h"

namespace coop
{
namespace inventory_query
{
// A rider callback can replace a later entity. Resolve its name again without creating a Lua object wrapper.
inline int lua_current_name(lua_State* L)
{
	u16 id = 0;
	if (lua_gettop(L) != 1 || !lua_api::arg_object_id(L, 1, id) || !g_pGameLevel || !mode().actor_is_player())
	{
		lua_pushnil(L);
		return 1;
	}
	auto* sim = ai().get_alife();
	const auto* entity = sim ? sim->objects().object(id, true) : nullptr;
	lua_pushstring(L, entity ? entity->name_replace() : nullptr);
	return 1;
}

// Only the process's own human actor is readable; the explicit id prevents a substituted Lua actor from reading it.
// Read every name in this call: an entity can be renamed without any inventory or release event.
inline int lua_item_names(lua_State* L)
{
	u16 actor_id = 0;
	if (lua_gettop(L) != 3 || !lua_api::arg_object_id(L, 1, actor_id)
		|| !lua_istable(L, 2) || !lua_istable(L, 3) || lua_rawequal(L, 2, 3)
		|| !g_pGameLevel || !g_actor || !mode().actor_is_player() || Actor()->ID() != actor_id)
	{
		lua_pushboolean(L, false);
		return 1;
	}
	const int old_ids = int(lua_objlen(L, 2)), old_names = int(lua_objlen(L, 3));
	int n = 0;
	auto* sim = ai().get_alife();
	for (PIItem item : Actor()->inventory().m_all)
	{
		const u16 id = item->object_id();
		lua_pushinteger(L, id);
		lua_rawseti(L, 2, ++n);
		const auto* entity = sim ? sim->objects().object(id, true) : nullptr;
		const LPCSTR name = entity ? entity->name_replace() : nullptr;
		if (name)
			lua_pushstring(L, name);
		else
			lua_pushboolean(L, false);
		lua_rawseti(L, 3, n);
	}
	for (int i = n + 1; i <= old_ids; ++i)
	{
		lua_pushnil(L);
		lua_rawseti(L, 2, i);
	}
	for (int i = n + 1; i <= old_names; ++i)
	{
		lua_pushnil(L);
		lua_rawseti(L, 3, i);
	}
	lua_pushboolean(L, true);
	return 1;
}
} // namespace inventory_query
} // namespace coop
