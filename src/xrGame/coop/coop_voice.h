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
bool tune_radio(u16 item, u16 frequency);
bool set_radio_events(bool emission, bool psi_storm);
bool radio_wheel(int direction);
int take_radio_steps();
bool take_radio_panel_request();
bool radio_transmitting();
int radio_signal();
u16 radio_tuned_frequency();
u16 radio_effective_frequency();
int radio_event();
int microphone_db();
bool microphone_sample_live();
int speech_range();
void set_calibration_capture(bool active);
bool apply_calibration(int floor_db, int whisper_db, int normal_db, int shout_db);
u32 input_device_count();
u32 output_device_count();
bool input_device_name(u32 index, char* out, size_t capacity);
bool output_device_name(u32 index, char* out, size_t capacity);
} // namespace voice
} // namespace coop
