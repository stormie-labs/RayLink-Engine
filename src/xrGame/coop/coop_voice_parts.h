// The voice module's own seams between its files (coop_voice.cpp: capture, listener, playback; coop_voice_relay.cpp: the
// decider's relay and the radios it keeps; coop_voice_radio.cpp: the radio in this player's hands). Not for other modules.
#pragma once
#include "xrCoop/coop_voice_rules.h"
#include "xrCoop/coop_session.h"
namespace coop
{
namespace voice
{
// coop_voice.cpp
const Settings& settings();
u32 map_stamp();
u16 character_of(PeerId peer);
bool position_of(PeerId peer, Fvector& pos);
bool local_actor_position(Fvector& pos);

// coop_voice_relay.cpp: the process that leads the level of the speaker
void relay_on_frame(PeerId from, Reader& r);
void relay_on_radio_state(PeerId from, Reader& r);
void relay_on_radio_down(PeerId from, Reader& r);
void relay_frame(u64 now);
void relay_peer_left(PeerId peer);
void relay_forget_world(); // what the relay kept of the world it led goes (a new world of this process)
void relay_reset();
const Drops& relay_drops();
void relay_status(char* out, size_t size);

// coop_voice_radio.cpp: this player's radio
void radio_on_sync(PeerId from, Reader& r);
void radio_frame(u64 now);
void radio_reset();
void radio_forget_world();
bool radio_input_enabled();
void clear_radio_signal();
// The set in this player's hands as its decider confirmed it (kind None: none, or not confirmed yet).
voice_radio::Radio local_radio();
bool radio_key_down();
} // namespace voice
} // namespace coop
