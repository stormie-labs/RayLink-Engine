#include "../stdafx.h"
#include "../SoundRender_Core.h"
#include "../SoundRender_Environment.h"
#include "coop_sound_environment.h"

namespace coop
{
bool sound_environment_at(const Fvector& point, SoundEnvironmentSample& out)
{
	if (!SoundRender || !SoundRender->is_ready())
	{
		return false;
	}
	const CSoundRender_Environment* env = SoundRender->get_environment(point);
	if (!env)
	{
		return false;
	}
	out.environment = env->Environment;
	out.name = *env->name;
	out.room = env->Room;
	out.room_hf = env->RoomHF;
	out.decay_time = env->DecayTime;
	out.decay_hf_ratio = env->DecayHFRatio;
	out.reflections = env->Reflections;
	out.reflections_delay = env->ReflectionsDelay;
	out.reverb = env->Reverb;
	out.reverb_delay = env->ReverbDelay;
	out.diffusion = env->EnvironmentDiffusion;
	out.density = env->Density;
	return true;
}
} // namespace coop
