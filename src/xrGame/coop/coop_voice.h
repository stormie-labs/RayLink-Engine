// RayLink — proximity voice, routed by the authority of the players' current level.
#pragma once

#include "xrCoop/coop_session.h"
#include "xrCoop/coop_voice_radio.h"

namespace coop
{
namespace voice
{
void install_server(Session& session);
void install_client(Endpoint& endpoint);
void register_console();
void frame(); // capture, relay and playback; called on the game thread
void reset();
void reset_world(); // clears local world audio while the session's voice stream continues
void print_status();
bool is_speaking(u16 avatar);
bool is_peer_speaking(PeerId peer);
bool is_peer_radio_speaking(PeerId peer);
bool is_local_speaking();
int player_volume(PeerId peer);
bool set_player_volume(PeerId peer, int volume);
bool tune_radio(u16 item, u16 frequency);
bool set_radio_events(bool emission, bool psi_storm);
u16 radio_tuned_frequency();
u16 radio_effective_frequency();
int radio_event();
bool take_radio_panel_request();
bool radio_wheel(int direction);
int take_radio_steps();
bool radio_transmitting();
int radio_signal();
int microphone_db();
int speech_range();
void set_calibration_capture(bool active);
void on_peer_left(PeerId peer);
u32 input_device_count();
u32 output_device_count();
bool input_device_name(u32 index, char* out, size_t capacity);
bool output_device_name(u32 index, char* out, size_t capacity);
} // namespace voice
} // namespace coop
