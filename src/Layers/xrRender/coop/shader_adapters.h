#pragma once

// Renderer-VM extensions own one material/element pair; no game Lua state is retained.
// Callbacks receive the original element, compiler and its three texture arguments.
namespace shader_adapters
{
constexpr const char* registry_key = "raylink.shader_adapters";

inline int register_adapter(lua_State* L)
{
    for (int i = 1; i <= 3; ++i)
    {
        luaL_checktype(L, i, LUA_TSTRING);
        if (!*lua_tostring(L, i)) return luaL_error(L, "shader adapter names must not be empty");
    }
    luaL_checktype(L, 4, LUA_TFUNCTION);
    const char* owner = lua_tostring(L, 1);
    const char* material = lua_tostring(L, 2);
    const char* element = lua_tostring(L, 3);
    lua_getfield(L, lua_upvalueindex(1), material);
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 1);
        lua_newtable(L);
        lua_pushvalue(L, -1);
        lua_setfield(L, lua_upvalueindex(1), material);
    }
    lua_getfield(L, -1, element);
    if (!lua_isnil(L, -1))
    {
        lua_getfield(L, -1, "owner");
        return luaL_error(L, "shader adapter %s/%s already belongs to %s; refused %s",
                          material, element, lua_tostring(L, -1), owner);
    }
    lua_pop(L, 1);
    lua_newtable(L);
    lua_pushvalue(L, 1); lua_setfield(L, -2, "owner");
    lua_pushvalue(L, 4); lua_setfield(L, -2, "callback");
    lua_setfield(L, -2, element);
    return 0;
}

inline void install(lua_State* L)
{
    lua_newtable(L);
    lua_pushvalue(L, -1);
    lua_setfield(L, LUA_REGISTRYINDEX, registry_key);
    lua_pushcclosure(L, register_adapter, 1);
    lua_setglobal(L, "register_shader_adapter");
}

// Push only the matching callback, leaving the stack unchanged when absent.
inline bool push(lua_State* L, const char* material, const char* element)
{
    const int top = lua_gettop(L);
    lua_getfield(L, LUA_REGISTRYINDEX, registry_key);
    if (lua_istable(L, -1))
    {
        lua_getfield(L, -1, material);
        if (lua_istable(L, -1))
        {
            lua_getfield(L, -1, element);
            if (lua_istable(L, -1))
            {
                lua_getfield(L, -1, "callback");
                if (lua_isfunction(L, -1))
                {
                    lua_replace(L, top + 1);
                    lua_settop(L, top + 1);
                    return true;
                }
            }
        }
    }
    lua_settop(L, top);
    return false;
}
}
