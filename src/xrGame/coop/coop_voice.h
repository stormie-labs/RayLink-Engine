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
// This listener's mute of the player of a character (local id); false: no player plays it. The choice is kept by his peer.
bool mute(u16 local, bool on);
bool muted(u16 local);
// This listener's volume of a player, 0..200 percent of what the distance leaves; false for himself or a full table.
bool set_player_volume(PeerId peer, u32 percent);
u32 player_volume(PeerId peer);
// A client's world is replaced inside the session (the group's load, a rejoin, a map move): keep choices and transmit order.
void keep_choices_through_next_reset();
void on_peer_left(PeerId peer);
// The radio (coop_voice_radio.cpp). The Lua of the radio names the set in the player's hands (local id, kNoId: none) and its
// frequency; false: no radio by its section, or no frequency.
bool tune_radio(u16 local, u16 frequency);
// The panel's key was pressed since the last call.
bool radio_panel_requested();
bool radio_wheel(int direction);
int take_radio_steps();
int radio_signal();
bool microphone_sample_live();
int speech_range();
void set_calibration_capture(bool active);
bool apply_calibration(int floor_db, int whisper_db, int normal_db, int shout_db);
struct RadioStatus
{
	int kind = 0; // voice_radio::Kind
	bool held = false, confirmed = false, transmitting = false;
	u16 tuned = 0, effective = 0;
	int event = 0; // voice_radio::Event
};
RadioStatus radio_status();
// The level decider's Lua: the world's emission and psi storm make the radios hop.
void set_radio_events(bool emission, bool psi_storm);
// The loudness of the microphone's last frame, dB of full scale (-100: none): the calibration of coop_voice_normal_db.
float microphone_db();
u32 input_device_count();
u32 output_device_count();
bool input_device_name(u32 index, char* out, size_t capacity);
bool output_device_name(u32 index, char* out, size_t capacity);
} // namespace voice
} // namespace coop
