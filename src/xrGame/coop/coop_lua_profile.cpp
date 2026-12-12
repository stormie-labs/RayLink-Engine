// Threads: LuaJIT calls on_sample on whichever thread runs Lua at that moment (the main thread or the GameThread worker, never
// both at once); the console command runs on the main thread between frames, when no Lua runs. g_lock keeps the tally and is
// held only for one add or one copy.
#include "stdafx.h"
#include "pch_script.h"
#include "coop_lua_profile.h"

#include "ai_space.h"
#include "script_engine.h"
#include "xrCoop/coop_lua_profile_rules.h"
#include "../../xrCore/fs_origin.h"

#include "../../xrEngine/XR_IOConsole.h"
#include "../../xrEngine/xr_ioc_cmd.h"

#include <vector>

namespace coop
{
namespace lua_profile
{
namespace
{
xrCriticalSection g_lock;
Tally g_tally;
// Main thread: the state the sampler runs on; nullptr: stopped. lua_close stops LuaJIT's sampler with its state, so a state that
// is no longer the script engine's means the sampler is gone.
lua_State* g_running = nullptr;

void on_sample(void*, lua_State* L, int samples, int vmstate)
{
	size_t len = 0;
	const char* where = luaJIT_profile_dumpstack(L, "", 1, &len);
	xrCriticalSectionGuard guard(g_lock);
	g_tally.add(std::string_view(where, len), samples, vmstate);
}

void forget_closed_state(lua_State* now)
{
	if (g_running && g_running != now)
	{
		::Msg("* [lua profile] the Lua state was replaced (a load or a new game): the sampler stopped with the old one");
		g_running = nullptr;
	}
}

void print(u32 rows)
{
	std::vector<Row> functions, files;
	u64 total, other;
	u64 states[kStates];
	{
		xrCriticalSectionGuard guard(g_lock);
		functions = g_tally.top_functions(rows);
		files = g_tally.top_sources(rows);
		total = g_tally.total();
		other = g_tally.other();
		for (size_t i = 0; i < kStates; ++i)
			states[i] = g_tally.state(i);
	}
	::Msg("* [lua profile] %llu samples%s", static_cast<unsigned long long>(total), g_running ? " (still sampling)" : "");
	if (!total)
		return;
	for (size_t i = 0; i < kStates; ++i)
		if (states[i])
			::Msg("*   %5.1f%% %s", share(states[i], total), state_name(i));
	::Msg("* [lua profile] script files (where the file system took each from):");
	for (const Row& r : files)
	{
		char origin[coop::fs_origin::kTextSize] = "";
		if (is_script_file(r.first))
			::fs_origin::describe("$game_scripts$", r.first.c_str(), origin, sizeof(origin));
		::Msg("*   %5.1f%% %8llu  %s%s%s%s", share(r.second, total), static_cast<unsigned long long>(r.second), r.first.c_str(),
			*origin ? "  (" : "", origin, *origin ? ")" : "");
	}
	::Msg("* [lua profile] functions:");
	for (const Row& r : functions)
		::Msg("*   %5.1f%% %8llu  %s", share(r.second, total), static_cast<unsigned long long>(r.second), r.first.c_str());
	if (other)
		::Msg("*   %5.1f%% %8llu  other functions past the first %u", share(other, total),
			static_cast<unsigned long long>(other), u32(kMaxFunctions));
	xrLogger::FlushLog();
}

class CCC_CoopLuaProfile : public IConsole_Command
{
public:
	CCC_CoopLuaProfile(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }

	void Execute(LPCSTR args) override
	{
		const Command c = parse_command(args ? args : "");
		lua_State* L = ai().script_engine().lua();
		forget_closed_state(L);
		switch (c.kind)
		{
		case Command::Start:
		{
			if (!L)
			{
				::Msg("! [lua profile] no Lua state yet");
				return;
			}
			if (g_running)
				luaJIT_profile_stop(g_running);
			char mode[8];
			sampler_mode(c.value, mode);
			luaJIT_profile_start(L, mode, &on_sample, nullptr);
			g_running = L;
			::Msg("* [lua profile] sampling every %u ms", c.value);
			return;
		}
		case Command::Stop:
			if (g_running)
				luaJIT_profile_stop(g_running);
			g_running = nullptr;
			::Msg("* [lua profile] stopped");
			return;
		case Command::Print:
			print(c.value);
			return;
		case Command::Clear:
		{
			xrCriticalSectionGuard guard(g_lock);
			g_tally.clear();
		}
			::Msg("* [lua profile] cleared");
			return;
		case Command::Bad:
			break;
		}
		TInfo info;
		Info(info);
		::Msg("! [lua profile] usage: %s %s", cName, info);
	}

	void Info(TInfo& I) override { xr_strcpy(I, "start [1..100 ms] | stop | print [1..200 rows] | clear"); }
};
} // namespace

void register_console()
{
	CMD1(CCC_CoopLuaProfile, "coop_lua_profile");
}
} // namespace lua_profile
} // namespace coop
