// Local voice API for Lua: strict local object IDs, cached state and explicit per-player receive mute.
#include "stdafx.h"
#include "pch_script.h"
#include "coop_voice.h"
#include "coop_lua.h"
#include "coop_manager.h"
#include "xrCoop/coop_voice_rules.h"
namespace coop
{
namespace voice
{
namespace
{
// Local object IDs only; the engine's voice channel owns wire identity and proximity.
int l_voice_speaking(lua_State* L)
{
	u16 id = 0;
	lua_pushboolean(L, lua_api::arg_object_id(L, 1, id) && voice::is_speaking(id));
	return 1;
}
int l_voice_self_speaking(lua_State* L)
{
	lua_pushboolean(L, voice::is_local_speaking());
	return 1;
}
int l_voice_status(lua_State* L)
{
	lua_pushstring(L, voice::status());
	return 1;
}
int l_voice_revision(lua_State* L)
{
	lua_pushnumber(L, voice::revision());
	return 1;
}
int l_voice_speakers(lua_State* L)
{
	const auto ids = voice::speakers();
	lua_createtable(L, int(ids.size()), 0);
	int i = 0;
	for (const u16 id : ids)
	{
		lua_pushnumber(L, id);
		lua_rawseti(L, -2, ++i);
	}
	return 1;
}
int l_voice_muted(lua_State* L)
{
	u16 id = 0;
	lua_pushboolean(L, lua_api::arg_object_id(L, 1, id) && voice::muted(id));
	return 1;
}
int l_voice_mute(lua_State* L)
{
	u16 id = 0;
	const bool valid = lua_api::arg_object_id(L, 1, id) && lua_isboolean(L, 2);
	if (valid)
	{
		voice::mute(id, lua_toboolean(L, 2) != 0);
	}
	lua_pushboolean(L, valid);
	return 1;
}
// A player by his peer (coop.players()): this listener's volume of him, 0..200 percent; nil when no such peer plays.
int l_voice_player_volume(lua_State* L)
{
	uint32_t peer = 0;
	if (!lua_api::arg_whole_u32(L, 1, double(kInvalidPeer - 1), peer) || !mgr().session().peer(peer))
	{
		lua_pushnil(L);
		return 1;
	}
	lua_pushnumber(L, lua_Number(voice::player_volume(peer)));
	return 1;
}
int l_voice_set_player_volume(lua_State* L)
{
	uint32_t peer = 0, percent = 0;
	const bool valid = lua_api::arg_whole_u32(L, 1, double(kInvalidPeer - 1), peer) &&
					   lua_api::arg_whole_u32(L, 2, double(Choices::kMaxVolume), percent) && mgr().session().peer(peer);
	lua_pushboolean(L, valid && voice::set_player_volume(peer, percent));
	return 1;
}
int l_voice_devices(lua_State* L)
{
	const bool input = lua_toboolean(L, 1) != 0;
	const u32 count = input ? voice::input_device_count() : voice::output_device_count();
	lua_createtable(L, int(count) + 1, 0);
	lua_createtable(L, 0, 2);
	lua_pushnumber(L, -1);
	lua_setfield(L, -2, "id");
	lua_pushstring(L, "Windows default");
	lua_setfield(L, -2, "name");
	lua_rawseti(L, -2, 1);
	int row = 1;
	for (u32 i = 0; i < count; ++i)
	{
		char name[256]{};
		if (!(input ? voice::input_device_name(i, name, sizeof(name))
					: voice::output_device_name(i, name, sizeof(name))))
		{
			continue;
		}
		lua_createtable(L, 0, 2);
		lua_pushnumber(L, i);
		lua_setfield(L, -2, "id");
		lua_pushstring(L, name);
		lua_setfield(L, -2, "name");
		lua_rawseti(L, -2, ++row);
	}
	return 1;
}
// voice_tune_radio(id, frequency): the set in the player's hands and its frequency; voice_tune_radio(nil): none.
int l_voice_tune_radio(lua_State* L)
{
	if (lua_isnoneornil(L, 1))
	{
		lua_pushboolean(L, voice::tune_radio(kNoId, 0));
		return 1;
	}
	u16 id = 0;
	u32 frequency = 0;
	const bool valid = lua_api::arg_object_id(L, 1, id) && lua_api::arg_whole_u32(L, 2, double(voice_radio::kMaxFrequency), frequency);
	lua_pushboolean(L, valid && voice::tune_radio(id, u16(frequency)));
	return 1;
}
int l_voice_radio_status(lua_State* L)
{
	const voice::RadioStatus r = voice::radio_status();
	lua_createtable(L, 0, 11);
	lua_pushinteger(L, voice::radio_signal());
	lua_setfield(L, -2, "signal");
	lua_pushinteger(L, int(std::lround(voice::microphone_db())));
	lua_setfield(L, -2, "level");
	lua_pushboolean(L, voice::microphone_sample_live());
	lua_setfield(L, -2, "mic_live");
	lua_pushinteger(L, voice::speech_range());
	lua_setfield(L, -2, "range");
	lua_pushnumber(L, r.kind);
	lua_setfield(L, -2, "kind");
	lua_pushboolean(L, r.held);
	lua_setfield(L, -2, "held");
	lua_pushboolean(L, r.confirmed);
	lua_setfield(L, -2, "confirmed");
	lua_pushboolean(L, r.transmitting);
	lua_setfield(L, -2, "tx");
	lua_pushnumber(L, r.tuned);
	lua_setfield(L, -2, "tuned_frequency");
	lua_pushnumber(L, r.effective);
	lua_setfield(L, -2, "effective_frequency");
	lua_pushnumber(L, r.event);
	lua_setfield(L, -2, "event");
	return 1;
}
int l_voice_radio_panel_requested(lua_State* L)
{
	lua_pushboolean(L, voice::radio_panel_requested());
	return 1;
}
// voice_radio_set_events(emission, psi_storm): the Lua of the level's decider; elsewhere nothing happens.
int l_voice_radio_set_events(lua_State* L)
{
	voice::set_radio_events(lua_toboolean(L, 1) != 0, lua_toboolean(L, 2) != 0);
	return 0;
}
int l_voice_radio_steps(lua_State* L)
{
	lua_pushinteger(L, voice::take_radio_steps());
	return 1;
}

int l_voice_calibration_capture(lua_State* L)
{
	voice::set_calibration_capture(lua_isboolean(L, 1) && lua_toboolean(L, 1) != 0);
	return 0;
}

int l_voice_apply_calibration(lua_State* L)
{
	double floor_db = 0, whisper_db = 0, normal_db = 0, shout_db = 0;
	const bool valid = lua_api::arg_whole(L, 1, -96, -30, floor_db) &&
		lua_api::arg_whole(L, 2, -96, 0, whisper_db) && lua_api::arg_whole(L, 3, -96, 0, normal_db) &&
		lua_api::arg_whole(L, 4, -96, 0, shout_db);
	lua_pushboolean(L, valid && voice::apply_calibration(int(floor_db), int(whisper_db), int(normal_db), int(shout_db)));
	return 1;
}

int l_voice_microphone_db(lua_State* L)
{
	lua_pushnumber(L, voice::microphone_db());
	return 1;
}

} // namespace
void register_lua(lua_State* L)
{
	static const luaL_Reg fns[] = {{"voice_speaking", &l_voice_speaking},
								   {"voice_self_speaking", &l_voice_self_speaking},
								   {"voice_status", &l_voice_status},
								   {"voice_revision", &l_voice_revision},
								   {"voice_speakers", &l_voice_speakers},
								   {"voice_mute", &l_voice_mute},
								   {"voice_muted", &l_voice_muted},
								   {"voice_player_volume", &l_voice_player_volume},
								   {"voice_set_player_volume", &l_voice_set_player_volume},
								   {"voice_devices", &l_voice_devices},
								   {"voice_tune_radio", &l_voice_tune_radio},
								   {"voice_radio_status", &l_voice_radio_status},
								   {"voice_radio_panel_requested", &l_voice_radio_panel_requested},
								   {"voice_radio_set_events", &l_voice_radio_set_events},
								   {"voice_radio_steps", &l_voice_radio_steps},
								   {"voice_calibration_capture", &l_voice_calibration_capture},
								   {"voice_apply_calibration", &l_voice_apply_calibration},
								   {"voice_microphone_db", &l_voice_microphone_db},
								   {nullptr, nullptr}};
	lua_api::fill(L, nullptr, fns);
}
} // namespace voice
} // namespace coop
