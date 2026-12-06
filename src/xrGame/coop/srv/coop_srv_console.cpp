// Сервер: только сервер мира и серверы карт (docs/MODES.md)
// Anomaly Coop — the server's console commands (docs/MODES.md section 6, "Консольные команды"): srv_levels_status,
// srv_levels_audit, srv_max_map_servers, srv_mapserver_linger, srv_map_servers_rev, srv_netstats, coop_mapserver_stats and the
// dedicated host's operator commands (srv/coop_dedicated.cpp).
//
// The three settings share storage with their old aliases, but only the srv_* names are saved in user.ltx.
// Registered once at the start of the process, with the Core's commands, by the server's layer (srv/coop_srv_mode.cpp
// ServerLayer::register_console, through the switchboard: coop_mode.cpp register_layers_console).
#include "stdafx.h"
#include "coop/srv/coop_dedicated.h"
#include "coop/srv/coop_mapserver_stats.h"
#include "coop/srv/coop_srv_layer.h"
#include "coop/srv/coop_srv_settings.h"
#include "coop/coop_levels.h"
#include "coop/coop_manager.h"
#include "../../../xrEngine/XR_IOConsole.h"
#include "../../../xrEngine/srv/coop_host_console.h"
#include "../../../xrEngine/xr_ioc_cmd.h"

namespace coop
{
namespace srv
{
namespace
{
class CCC_SrvLevelsStatus : public IConsole_Command
{
public:
	CCC_SrvLevelsStatus(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override { levels::print_status(); }
	void Info(TInfo& I) override { xr_strcpy(I, "the server's maps: the switches, this level, who is on it, the map servers"); }
};

class CCC_SrvLevelsAudit : public IConsole_Command
{
public:
	CCC_SrvLevelsAudit(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override { levels::xfer_audit_now(); }
	void Info(TInfo& I) override { xr_strcpy(I, "the server's maps: check now that every object has exactly one owner"); }
};

class CCC_SrvNetStats final : public IConsole_Command
{
public:
	CCC_SrvNetStats(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Info(TInfo& I) override { xr_strcpy(I, "ENet payload bytes per second over five seconds, by connection"); }
	void Execute(LPCSTR) override
	{
		uint64_t total_out = 0, total_in = 0;
		for (const PeerTraffic& stats : mgr().session().peer_traffic())
		{
			string32 peer;
			xr_sprintf(peer, "%u", unsigned(stats.id));
			print_rate(peer, stats.out_5s, stats.in_5s);
			total_out += stats.out_5s;
			total_in += stats.in_5s;
		}
		print_rate("total", total_out, total_in);
	}

private:
	static void print_rate(const char* peer, uint64_t out, uint64_t in)
	{
		string128 line;
		xr_sprintf(line, "@rl net peer=%s out=%llu in=%llu", peer,
			static_cast<unsigned long long>(out / 5), static_cast<unsigned long long>(in / 5));
		::Msg("%s", line);
		// The console's ordinary log filter shows raw @rl lines only at level 2.
		if (coop_console::log_level() < 2)
			coop_console::print(line);
	}
};

// The old coop_* name of a setting: typed, or read from user.ltx, it sets the same variable within the same
// bounds, and it is never saved. CCC_SaveCFG writes every command in name order and user.ltx runs in file order: with both names
// saved, the srv_* line (after the coop_* one) won over an edit of the coop_* one. A user.ltx of an older build (coop_* lines) is
// read once and saved under the srv_* names from then on.
class CCC_SrvOldName final : public CCC_Integer
{
public:
	CCC_SrvOldName(LPCSTR N, int* V, int lo, int hi) : CCC_Integer(N, V, lo, hi) {}
	void Save(IWriter*) override {}
};
} // namespace

void register_console()
{
	// The machine ceiling bounds how many maps can be served as the player count rises.
	CMD4(CCC_Integer, "srv_max_map_servers", &settings::g_coop_max_map_servers, 0, 7);
	// machine setting, seconds, default 600: how long the map emptied last stays; every other empty map at most 60 s, none with < 2 GB free
	CMD4(CCC_Integer, "srv_mapserver_linger", &settings::g_coop_mapserver_linger, 0, 3600);
	CMD4(CCC_Integer, "srv_map_servers_rev", &settings::g_coop_map_servers_rev, 0, 1); // saved to make default migration run once
	CMD1(CCC_SrvLevelsStatus, "srv_levels_status");
	CMD1(CCC_SrvLevelsAudit, "srv_levels_audit");
	if (dedicated::on())
	{
		CMD1(CCC_SrvNetStats, "srv_netstats");
	}

	// Legacy names for loading the machine settings; user.ltx saves the srv_* names only.
	CMD4(CCC_SrvOldName, "coop_max_map_servers", &settings::g_coop_max_map_servers, 0, 7);
	CMD4(CCC_SrvOldName, "coop_mapserver_linger", &settings::g_coop_mapserver_linger, 0, 3600);
	CMD4(CCC_SrvOldName, "coop_map_servers_rev", &settings::g_coop_map_servers_rev, 0, 1);

	register_mapserver_stats_console();
	dedicated::register_console(); // coop_players, coop_kick, coop_time, coop_world, coop_console_log
}
} // namespace srv
} // namespace coop
