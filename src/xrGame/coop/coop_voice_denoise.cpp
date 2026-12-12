// The microphone's noise suppressor: RNNoise over a 48 kHz capture, down to one wire frame.
#include "stdafx.h"
#include "coop_voice_denoise.h"
#include "../../3rd party/rnnoise/include/rnnoise.h"
#include <array>

namespace coop
{
namespace voice
{
namespace denoise
{
namespace
{
DenoiseState* g_state = nullptr;
Decimator g_decimator;
std::array<float, kDenoiseCapture> g_frames{};
} // namespace

bool open()
{
	close();
	if (rnnoise_get_frame_size() != int(kDenoiseFrame))
	{
		::Msg("! [coop] voice: RNNoise takes frames of %d samples, the capture makes %u: no noise suppression",
			  rnnoise_get_frame_size(), u32(kDenoiseFrame));
		return false;
	}
	g_state = rnnoise_create(nullptr);
	if (!g_state)
	{
		::Msg("! [coop] voice: cannot create the RNNoise state: no noise suppression");
		return false;
	}
	g_decimator.reset();
	return true;
}

void close()
{
	if (g_state)
	{
		rnnoise_destroy(g_state);
		g_state = nullptr;
	}
}

bool run(const int16_t* in, Pcm& out)
{
	if (!g_state)
	{
		return false;
	}
	for (size_t i = 0; i < kDenoiseCapture; ++i)
	{
		g_frames[i] = float(in[i]);
	}
	// RNNoise takes and gives samples on the 16-bit scale; it may work in place.
	for (size_t at = 0; at < kDenoiseCapture; at += kDenoiseFrame)
	{
		rnnoise_process_frame(g_state, g_frames.data() + at, g_frames.data() + at);
	}
	g_decimator.run(g_frames.data(), out);
	return true;
}
} // namespace denoise
} // namespace voice
} // namespace coop
