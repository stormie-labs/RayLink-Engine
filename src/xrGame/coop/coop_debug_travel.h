// Debug travel queries are made only on demand, on the game thread.
#pragma once
struct lua_State;
namespace coop::debug::destinations
{
// A refused move, the end of a session or the loss of debug permission.
void cancel();
void register_lua(lua_State* L);
} // namespace coop::debug::destinations
