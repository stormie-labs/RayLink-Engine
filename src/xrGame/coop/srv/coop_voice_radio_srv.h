// The world server's part of the radios of the voice: a walkie frame of one level goes to the map servers of the other levels.
#pragma once
#include "xrCoop/coop_session.h"
namespace coop
{
namespace voice_srv
{
// VoiceRadioUp from the bridges (WorldServerMode::install).
void install_world(Session& s);
} // namespace voice_srv
} // namespace coop
