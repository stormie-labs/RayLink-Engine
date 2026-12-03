#include "stdafx.h"
#include "coop_srv_settings.h"
#include "xrCoop/srv/coop_levels_dynamic.h"

namespace coop::srv::settings
{
int g_coop_max_map_servers = levels::kDefaultMaxMapServers;
int g_coop_mapserver_linger = levels::kDefaultLingerMs / 1000;
int g_coop_map_servers_rev = 0;

// The revision is saved with the settings so only machines with the old defaults are migrated once.
void settle_machine_settings()
{
	if (g_coop_map_servers_rev >= 1)
		return;
	g_coop_map_servers_rev = 1;
	if (g_coop_max_map_servers == 3)
	{
		g_coop_max_map_servers = int(levels::kDefaultMaxMapServers);
		::Msg("[coop] levels: coop_max_map_servers was the old default 3: it is %d now (build 50, the cap follows the players)",
		    g_coop_max_map_servers);
	}
	if (g_coop_mapserver_linger == 60)
	{
		g_coop_mapserver_linger = int(levels::kDefaultLingerMs / 1000);
		::Msg("[coop] levels: coop_mapserver_linger was the old default 60 s: it is %d s now (build 50, for the map emptied last)",
		    g_coop_mapserver_linger);
	}
}

uint32_t map_capacity(uint32_t players)
{
	return levels::map_server_cap(players, uint32_t(_max(0, g_coop_max_map_servers)));
}
}
