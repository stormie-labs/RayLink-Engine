#include "stdafx.h"
#include "../../xrEngine/XR_IOConsole.h"
#include "../../xrEngine/xr_ioc_cmd.h"
#include "coop_manager.h"
#include "coop_join.h"
#include "coop_sync.h"
#include "coop_requests.h"
#include "coop_survival.h"
#include "coop_presence.h"
#include "coop_router.h" // coop_writer_gate
#include "coop_script.h"
#include "coop_checkpoints.h"
#include "coop_death.h"
#include "coop_rest.h"
#include "coop_autosave.h"
#include "coop_pip.h"
#include "coop_ai.h" // scheduler viewers
#include "coop_levels.h"
#include "coop_debug.h"
#include "coop_entities.h"
#include "coop_health_ledger.h"
#include "coop_items.h"
#include "coop_lua_errors.h"
#include "coop_lua_profile.h"
#include "coop_money.h"
#include "coop_story.h"
#include "coop_vehicles.h"
#include "xrCoop/coop_limits.h"
#include "xrCoop/coop_mode.h" // the layers' own commands
#include "../../xrEngine/coop/coop_console_port.h"
#include "../../xrEngine/coop/coop_frame_pacing.h"
#include "../../xrEngine/coop/coop_hang_watchdog.h"
#include "../../xrEngine/coop/coop_perf_overlay.h"

#include <cstdlib>

namespace coop
{
// "1.2.3.4:5678" / "1.2.3.4" / "[::1]:5678" -> address + port. Also used by coop.connect (coop_script.cpp).
bool parse_endpoint(LPCSTR args, xr_string& address, u16& port)
{
	xr_string s = args;
	while (!s.empty() && s.front() == ' ') s.erase(0, 1);
	while (!s.empty() && s.back() == ' ') s.pop_back();
	if (s.empty())
		return false;
	port = kDefaultPort;
	size_t colon = s.rfind(':');
	if (s.front() == '[')
	{
		size_t close = s.find(']');
		if (close == xr_string::npos)
			return false;
		address = s.substr(1, close - 1);
		if (close + 1 < s.size() && s[close + 1] == ':')
			port = (u16)std::atoi(s.c_str() + close + 2);
		return !address.empty() && port != 0;
	}
	if (colon != xr_string::npos && s.find(':') == colon)
	{
		address = s.substr(0, colon);
		port = (u16)std::atoi(s.c_str() + colon + 1);
	}
	else
		address = s;
	return !address.empty() && port != 0;
}

namespace
{
class CCC_CoopHost : public IConsole_Command
{
public:
	CCC_CoopHost(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR args) override
	{
		u16 port = kDefaultPort;
		if (args && *args)
			port = (u16)std::atoi(args);
		if (!port)
		{
			::Msg("! usage: coop_host [port]");
			return;
		}
		if (mgr().start_host(port))
			script::note_start(nullptr, port); // the co-op menu shows the port
		else if (!mgr().active())
			script::note_start_failed("coop_host failed, see the log");
	}
	void Info(TInfo& I) override { xr_strcpy(I, "host a co-op session for the current game: coop_host [port]"); }
};

class CCC_CoopConnect : public IConsole_Command
{
public:
	CCC_CoopConnect(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR args) override
	{
		xr_string address;
		u16 port = 0;
		if (!parse_endpoint(args, address, port))
		{
			::Msg("! usage: coop_connect <ip>[:port]");
			return;
		}
		if (mgr().start_client(address.c_str(), port))
			script::note_start(address.c_str(), port); // the co-op menu shows the address
	}
	void Info(TInfo& I) override { xr_strcpy(I, "join a co-op session: coop_connect <ip>[:port]"); }
};

class CCC_CoopDisconnect : public IConsole_Command
{
public:
	CCC_CoopDisconnect(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override
	{
		if (mgr().active())
			script::note_user_stop(); // the co-op menu: not an error
		mgr().stop("left the session");
	}
	void Info(TInfo& I) override { xr_strcpy(I, "leave or close the co-op session"); }
};

class CCC_CoopStatus : public IConsole_Command
{
public:
	CCC_CoopStatus(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override { mgr().print_status(); }
	void Info(TInfo& I) override { xr_strcpy(I, "co-op session status, players, RTT and traffic by message type"); }
};

class CCC_CoopInventory : public IConsole_Command
{
public:
	CCC_CoopInventory(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override
	{
		items::print_inventory();
		xrLogger::FlushLog();
	}
	void Info(TInfo& I) override { xr_strcpy(I, "local weapon, ammunition and item-sync diagnostic"); }
};

class CCC_CoopChat : public IConsole_Command
{
public:
	CCC_CoopChat(LPCSTR N) : IConsole_Command(N) { bLowerCaseArgs = false; }
	void Execute(LPCSTR args) override { mgr().send_chat(args); }
	void Info(TInfo& I) override { xr_strcpy(I, "send a chat line to all players"); }
};

class CCC_CoopNetSim : public IConsole_Command
{
public:
	CCC_CoopNetSim(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR args) override
	{
		NetSim sim;
		if (args && *args && xr_strcmp(args, "off"))
		{
			unsigned lag = 0, jitter = 0;
			float loss_pct = 0.f;
			const int n = sscanf(args, "%u %u %f", &lag, &jitter, &loss_pct);
			if (n < 1)
			{
				::Msg("! usage: coop_netsim <lag_ms> [jitter_ms] [loss_percent] | off");
				return;
			}
			sim.lag_ms = lag;
			sim.jitter_ms = jitter;
			sim.loss = loss_pct / 100.f;
		}
		mgr().set_netsim(sim);
	}
	void Info(TInfo& I) override { xr_strcpy(I, "emulate a bad network: coop_netsim <lag_ms> [jitter_ms] [loss_%] | off"); }
};

class CCC_CoopAcceptTransition : public IConsole_Command
{
public:
	CCC_CoopAcceptTransition(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override { join::accept_transition(); }
	void Info(TInfo& I) override { xr_strcpy(I, "host: move the group now through the level exit somebody waits at"); }
};

// The keys of the waiting point of a level change (scripts\coop_hud_transition.script holds them and runs these).
class CCC_CoopTransitionConsent : public IConsole_Command
{
public:
	CCC_CoopTransitionConsent(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override { join::transition_consent(); }
	void Info(TInfo& I) override { xr_strcpy(I, "away from the level exit the group waits at: go with the group from here"); }
};

class CCC_CoopTransitionCancel : public IConsole_Command
{
public:
	CCC_CoopTransitionCancel(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override { join::transition_cancel(); }
	void Info(TInfo& I) override { xr_strcpy(I, "waiting at a level exit: not ready any more (until you leave the zone)"); }
};

class CCC_CoopTransitionConfirm : public IConsole_Command
{
public:
	CCC_CoopTransitionConfirm(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override { join::transition_confirm(); }
	void Info(TInfo& I) override { xr_strcpy(I, "client: yes to the host's trip to another level (a guide)"); }
};

class CCC_CoopDump : public IConsole_Command
{
public:
	CCC_CoopDump(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR args) override { sync::dump_state(args); }
	void Info(TInfo& I) override { xr_strcpy(I, "write a comparable world-state snapshot to the log: coop_dump [object id]"); }
};

class CCC_CoopParity : public IConsole_Command
{
public:
	CCC_CoopParity(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR args) override { script::parity_command(args); }
	void Info(TInfo& I) override { xr_strcpy(I, "host: every machine writes its world to logs\\coop_parity_<tag>_<role>.tsv: coop_parity [tag]"); }
};
} // namespace

// Every command and setting of the co-op, once at the start of the process, before user.ltx is read: a command registered
// later would be "Unknown command" for its saved line.
void register_console_commands()
{
	CMD1(CCC_CoopHost, "coop_host");
	CMD1(CCC_CoopConnect, "coop_connect");
	CMD1(CCC_CoopDisconnect, "coop_disconnect");
	CMD1(CCC_CoopStatus, "coop_status");
	CMD1(CCC_CoopInventory, "coop_inventory");
	CMD1(CCC_CoopChat, "coop_chat");
	CMD1(CCC_CoopNetSim, "coop_netsim");
	CMD1(CCC_CoopDump, "coop_dump");
	CMD1(CCC_CoopParity, "coop_parity");
	CMD1(CCC_CoopAcceptTransition, "coop_accept_transition");
	CMD1(CCC_CoopTransitionConsent, "coop_transition_consent");
	CMD1(CCC_CoopTransitionCancel, "coop_transition_cancel");
	CMD1(CCC_CoopTransitionConfirm, "coop_transition_confirm");
	CMD3(CCC_String, "coop_nick", g_coop_nick, sizeof(g_coop_nick));
	CMD4(CCC_Integer, "coop_friendly_fire", &g_coop_friendly_fire, 0, 1); // host setting
	CMD4(CCC_Integer, "coop_diag_stacks", &g_coop_diag_stacks, 0, 1); // C++ stacks of coop::diag (stall 1-2 min)
	CMD4(CCC_Integer, "coop_diag_fail_swap", &g_coop_diag_fail_swap, 0, 1); // a live check of a session lost while the world loads
	CMD4(CCC_Integer, "coop_max_new_characters", &g_coop_max_new_characters, int(limits::kNewCharactersMin),
	    int(limits::kNewCharactersMax)); // host setting
	survival::register_console();
	checkpoints::register_console();
	death::register_console();
	rest::register_console();
	autosave::register_console();
	presence::register_console();
	entities::register_console();
	npc_ai::register_console(); // scheduler viewers: coop_viewer_range, coop_viewer_frame_radius
	register_layers_console(); // the layers' own commands and settings, in every process
	debug::register_console(); // coop_debug, coop_dbg, coop_ini_stats, coop_memory_map
	lua_errors::register_console(); // coop_lua_errors (Lua errors survived in a session)
	lua_profile::register_console(); // coop_lua_profile (LuaJIT's sampler: the heaviest functions and script files)
	coop_perf_overlay::register_console(); // perf_overlay, perf_overlay_pos (the performance overlay of xrEngine)
	coop_console_port::install(); // -console_port: console lines from a tool on this PC over 127.0.0.1 (xrEngine)
	coop_frame_pacing::register_console(); // frame_pacing_smooth (off by default: early frames wait for a steady interval)
	coop_hang_watchdog::install(); // hang_watchdog_sec: a main thread without frames that long closes the process with a dump
	health_ledger::register_console(); // coop_health_ledger (the own actor's health ledger, a diagnostic)
	vehicles::register_console(); // coop_vehicle_enter, coop_vehicle_drive, coop_vehicle_exit, coop_vehicle_status
	router::register_console(); // coop_writer_gate (log until it is switched: the census only)
	money::register_commands(); // coop_money_*
	story::register_console(); // coop_tasks_resync, coop_share_rewards
	pip::register_console(); // pip_zoom_rate, pip_look_scale
}
} // namespace coop
