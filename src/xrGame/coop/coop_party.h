#pragma once

#include "xrCoop/coop_protocol.h"
#include "character_community.h"

struct lua_State;

namespace coop
{
class Session;
class Endpoint;

namespace party
{
void install_server(Session& session);
void install_client(Endpoint& endpoint);
void reset();
void frame();
bool factions_hostile(CHARACTER_COMMUNITY_INDEX first, CHARACTER_COMMUNITY_INDEX second);
bool client_shows_peer(PeerId peer);
void on_peer_left(PeerId peer);
void on_level_change(PeerId peer);
void on_ready(PeerId peer);
int lua_invite(lua_State* L);
int lua_answer(lua_State* L);
int lua_leave(lua_State* L);
int lua_kick(lua_State* L);
int lua_state(lua_State* L);
int lua_quest_characters(lua_State* L);
}
}
