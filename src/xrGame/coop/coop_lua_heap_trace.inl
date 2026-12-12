// Included once by Level.cpp. The frame probe calls this only after a parallel
// step reports completion, while the worker still owns access to the Lua state.
namespace dx12::trace
{
UINT64 LuaHeapBytes()
{
    auto* state = ai().script_engine().lua();
    const auto kib = static_cast<UINT64>(lua_gc(state, LUA_GCCOUNT, 0));
    return kib * 1024 + static_cast<UINT64>(lua_gc(state, LUA_GCCOUNTB, 0));
}
}
