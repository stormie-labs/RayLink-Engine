#include "stdafx.h"
#include "script_sound_deferred.h"

#include <mutex>
#include <vector>

namespace script_sound_deferred
{
namespace
{
thread_local bool in_parallel_gc = false;
std::mutex pending_mutex;
std::vector<ref_sound> pending;

void destroy_now(ref_sound& sound)
{
#ifdef DEBUG
	// Feedback belongs to the sound processor until its frame task finishes.
	THROW3(!sound._feedback(), "playing sound is not completed, but is destroying",
	       sound._handle() ? sound._handle()->file_name() : "unknown");
#endif
	sound.destroy();
}
}

ParallelGCScope::ParallelGCScope() : previous(in_parallel_gc)
{
	in_parallel_gc = true;
}

ParallelGCScope::~ParallelGCScope()
{
	in_parallel_gc = previous;
}

void destroy(ref_sound& sound)
{
	if (!in_parallel_gc)
	{
		destroy_now(sound);
		return;
	}

	std::lock_guard<std::mutex> lock(pending_mutex);
	pending.emplace_back();
	// Transfer the owning reference without reading the emitter or releasing its data.
	pending.back()._p.swap(sound._p);
}

void drain()
{
	std::lock_guard<std::mutex> lock(pending_mutex);
	for (ref_sound& sound : pending)
		destroy_now(sound);
	pending.clear();
}
}
