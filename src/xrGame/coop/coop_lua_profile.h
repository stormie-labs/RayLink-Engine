// Anomaly Coop — the Lua sampling profile, console command coop_lua_profile:
//   coop_lua_profile start [ms]    LuaJIT's timer sampler on the game's Lua state, a sample every 1..100 ms (1 by default)
//   coop_lua_profile stop          stops it; the tally stays for print
//   coop_lua_profile print [rows]  the heaviest functions and script files to the log (20 rows by default), with the VM states;
//                                  each script file with the archive or folder the file system took it from (xrCore/fs_origin.h)
//   coop_lua_profile clear         forgets the tally
// A diagnostic: nothing runs until start. It profiles the process it is typed in, the same in either mode and in a single
// player game. The tally is xrCoop/coop_lua_profile_rules.h.
#pragma once

namespace coop
{
namespace lua_profile
{
void register_console(); // coop_lua_profile
} // namespace lua_profile
} // namespace coop
