#pragma once

using models_set = xr_unordered_set<xr_string>;

struct prefetch_event
{
	NET_Packet p;
	models_set models;
	u16 id;
	bool hasAlifeObject;
};

struct SpawnPrefetchData
{
	bool hasAlifeObject;
};

using prefetch_event_queue = xr_vector<prefetch_event>;
using spawn_events_data_map = xr_unordered_flat_map<u16, SpawnPrefetchData>;

struct LevelPrefetchLife;
