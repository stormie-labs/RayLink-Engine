#pragma once

#include <cstdint>

namespace coop::srv::settings
{
extern int g_coop_max_map_servers;
extern int g_coop_mapserver_linger;
extern int g_coop_map_servers_rev;

void settle_machine_settings();
uint32_t map_capacity(uint32_t players);
}
