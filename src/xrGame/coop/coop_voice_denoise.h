// The microphone's noise suppressor: RNNoise over a 48 kHz capture, down to one wire frame.
#pragma once
#include "xrCoop/coop_voice_rules.h"

namespace coop
{
namespace voice
{
namespace denoise
{
// A capture at 48 kHz starts: the suppressor's state is made new. False: it cannot be made, the capture stays at kRate.
bool open();
void close();
// One capture buffer (kDenoiseCapture samples at 48 kHz) into one wire frame at kRate. False when no suppressor is open.
bool run(const int16_t* in, Pcm& out);
} // namespace denoise
} // namespace voice
} // namespace coop
