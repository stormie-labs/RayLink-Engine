// The tables of the other modules inside the `coop` script namespace; see coop_script.h register_module_tables.
#include "stdafx.h"
#include "pch_script.h"
#include "coop_script.h"
#include "coop_money.h"
#include "coop_router.h"
#include "coop_sync_api.h"
#include "coop_game_settings.h"
#include "coop_join.h"
#include "coop_levels.h"
#include "coop_debug.h"
#include "coop_objects.h"
#include "coop_voice.h"
#include "coop_vehicles.h"
#include "coop_progress.h"
#include "coop_initial_state.h"
#include "coop_player_touch.h"
#include "coop_checkpoints.h"
#include "coop_rest.h"
#include "coop_autosave.h"
#include "coop_pip.h"
#include "xrCoop/coop_mode.h" // register_layers_lua (the server's srv.*)

namespace coop
{
namespace script
{
void register_module_tables(lua_State* L)
{
	money::register_lua(L); // coop.money_give / money_grant / money_set / money_of / talk_lock_of
	router::register_lua(L); // coop.route.of / runs / note / none_functions (scripts\coop_route.script)
	syncapi::register_lua(L); // coop.sync.* (coop_sync_api.h)
	game::register_lua(L); // coop.game.* (coop_game_settings.h)
	join::register_lua(L); // transition wait: coop.transition() (coop_join.cpp, scripts\coop_hud_transition.script)
	levels::register_lua(L); // coop.levels.*, coop.is_world_server / is_player / is_mirror (coop_levels.cpp)
	register_layers_lua(L); // the layers' own tables: the server's srv.* (srv/coop_srv_script.cpp)
	debug::register_lua(L); // coop.debug.* (coop_debug.h)
	objects::register_lua(L); // coop.loop_path, coop.loop_path_rule (coop_objects.h)
	voice::register_lua(L);
	vehicles::register_lua(L); // coop.vehicle.status / exit (coop_vehicles.h)
	progress::register_lua(L); // coop.progress.* (coop_progress.h)
	items::register_lua(L); // coop.items.set_initial(id, t) (coop_initial_state.h)
	player_touch::register_lua(L); // coop.player_touch_zones({id, ...}) (scripts\coop_transition_route.script)
	checkpoints::register_lua(L); // coop.checkpoint.* (coop_checkpoints.h)
	rest::register_lua(L); // coop.rest.* (coop_rest.h)
	autosave::register_lua(L); // coop.autosave.* (coop_autosave.h): the Restore window, coop_saves.script
	pip::register_lua(L); // coop.pip.* (coop_pip.h): a script's optic for the lens view
}
} // namespace script
} // namespace coop
