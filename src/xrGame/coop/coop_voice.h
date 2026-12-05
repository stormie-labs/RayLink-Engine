// RayLink — proximity voice, routed by the authority of the players' current level.
#pragma once

#include "xrCoop/coop_session.h"

namespace coop
{
namespace voice
{
void install_server(Session& session);
void install_client(Endpoint& endpoint);
void register_console();
void frame(); // capture, relay and playback; called on the game thread
void reset();
void print_status();
bool is_speaking(u16 avatar);
bool is_local_speaking();
u32 input_device_count();
u32 output_device_count();
bool input_device_name(u32 index, char* out, size_t capacity);
bool output_device_name(u32 index, char* out, size_t capacity);
} // namespace voice
} // namespace coop
