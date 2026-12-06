#pragma once

struct ref_sound;

namespace script_sound_deferred
{
class ParallelGCScope
{
public:
	ParallelGCScope();
	~ParallelGCScope();
	ParallelGCScope(const ParallelGCScope&) = delete;
	ParallelGCScope& operator=(const ParallelGCScope&) = delete;

private:
	bool previous;
};

void destroy(ref_sound& sound);
void drain();
}
