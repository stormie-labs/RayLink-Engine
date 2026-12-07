// Proximity voice: main-thread capture, authenticated level relay and playback.
#pragma once
#include "xrCoop/coop_session.h"
struct lua_State;
namespace coop
{
namespace voice
{
void install_server(Session& session);
void install_client(Endpoint& endpoint);
void register_console();
void register_lua(lua_State* L);
void frame();
void reset();
void print_status();
bool is_speaking(u16 local);
bool is_local_speaking();
const char* status();
u32 revision();
std::vector<u16> speakers();
void mute(u16 local, bool on);
bool muted(u16 local);
u32 input_device_count();
u32 output_device_count();
bool input_device_name(u32 index, char* out, size_t capacity);
bool output_device_name(u32 index, char* out, size_t capacity);
} // namespace voice
} // namespace coop
