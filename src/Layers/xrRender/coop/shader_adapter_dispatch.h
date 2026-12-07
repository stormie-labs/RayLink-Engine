#pragma once
#include "shader_adapters.h"

namespace shader_adapters
{
template <typename Compiler>
void compile(lua_State* L, const char* material, const char* name, Compiler& compiler,
             const char* base, const char* second, const char* detail)
{
    luabind::object shader = luabind::get_globals(L)[material];
    luabind::object original = shader[name];
    if (push(L, material, name))
    {
        luabind::object callback(L);
        callback.set(); // this fork consumes the stack value through object::set
        luabind::functor<void> adapter = luabind::object_cast<luabind::functor<void>>(callback);
        adapter(original, compiler, base, second, detail);
    }
    else
    {
        luabind::functor<void> element = luabind::object_cast<luabind::functor<void>>(original);
        element(compiler, base, second, detail);
    }
}
}
