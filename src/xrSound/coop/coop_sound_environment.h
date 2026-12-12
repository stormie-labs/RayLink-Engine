#pragma once
// The EAX environment of the sound geometry at a point, copied out of the sound core for game code that has no OpenAL headers.

namespace coop
{
struct SoundEnvironmentSample
{
	u32 environment = 0;
	const char* name = nullptr; // borrowed from the sound library for this sample
	float room = 0.f, room_hf = 0.f, decay_time = 0.f, decay_hf_ratio = 0.f, reflections = 0.f, reflections_delay = 0.f;
	float reverb = 0.f, reverb_delay = 0.f, diffusion = 0.f, density = 0.f;
};

// False while sound is not ready or no environment holds the point; the values are gains, as the sound core keeps them.
bool sound_environment_at(const Fvector& point, SoundEnvironmentSample& out);
} // namespace coop
