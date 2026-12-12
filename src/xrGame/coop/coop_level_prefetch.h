#pragma once
#include "../../xrCoop/coop_prefetch_life.h"
#include "coop_level_prefetch_types.h"

#ifdef SPAWN_ANTIFREEZE
// coop: the thread's life is per level and outlives nothing (xrCoop/coop_prefetch_life.h). The stock code had
// one static event for every level, a stop flag and a lock inside the CLevel, and ~CLevel freed the containers before it
// signalled the thread, without waiting: a batch in flight wrote into freed memory (0xC0000374 at level change).
struct PrefetchLock // xrSRWLock with the names of std::shared_mutex
{
	xrSRWLock raw;
	void lock() { raw.AcquireExclusive(); }
	void unlock() { raw.ReleaseExclusive(); }
	void lock_shared() { raw.AcquireShared(); }
	void unlock_shared() { raw.ReleaseShared(); }
};

class PrefetchEvent // a manual-reset Win32 event, closed by its owner
{
public:
	PrefetchEvent() : h(CreateEvent(nullptr, TRUE, FALSE, nullptr)) {}
	~PrefetchEvent()
	{
		if (h)
			CloseHandle(h);
	}
	PrefetchEvent(const PrefetchEvent&) = delete;
	PrefetchEvent& operator=(const PrefetchEvent&) = delete;
	void set() { SetEvent(h); }
	void reset() { ResetEvent(h); }
	bool wait(u32 ms) { return WaitForSingleObject(h, ms) == WAIT_OBJECT_0; }

private:
	HANDLE h;
};
static_assert(coop::prefetch::kForever == INFINITE, "coop::prefetch::kForever is passed to WaitForSingleObject");

struct LevelPrefetchLife : coop::prefetch::Life<PrefetchLock, PrefetchEvent>
{
};

extern BOOL spawn_antifreeze_debug;

// The level's containers as the prefetch thread sees them; coop::prefetch::run calls these under the level's lock.
struct PrefetchWork
{
	using Batch = prefetch_event_queue;

	NET_Queue_Event* spawn_events;
	spawn_events_data_map* spawn_events_data;
	prefetch_event_queue* prefetch_events;
	models_set* prefetched_models;
	LevelPrefetchLife* life;

	bool empty_locked() const
	{
		if (!prefetch_events->empty())
			return false;
		if (spawn_antifreeze_debug) Msg("[ProcessPrefetchEvents] called, but prefetch_events queue is empty");
		return true;
	}
	void take_locked(Batch& batch)
	{
		if (spawn_antifreeze_debug) Msg("[ProcessPrefetchEvents] started, queue size %d", prefetch_events->size());
		batch.swap(*prefetch_events); // move the events to temp queue, so we can continue processing prefetch_events in the main thread
	}
	bool known_locked(const xr_string& model) const { return prefetched_models->find(model) != prefetched_models->end(); }
	void prefetch(const xr_string& model)
	{
		PROF_EVENT("ProcessPrefetchEvents");
		if (spawn_antifreeze_debug) Msg("[ProcessPrefetchEvents] Prefetching model '%s' for spawn event", model.c_str());
		::Render->models_PrefetchOne(model.c_str(), false);
	}
	void remember_locked(const xr_string& model)
	{
		prefetched_models->insert(model); // add model to prefetched models set to avoid double prefetching
	}
	void deliver_locked(Batch& batch)
	{
		for (auto& E : batch)
		{
			spawn_events->insert(E.p); // reinsert the event to spawn_events queue for further processing
			spawn_events_data->emplace(E.id, SpawnPrefetchData{E.hasAlifeObject});
		}
		if (spawn_antifreeze_debug) Msg("[ProcessPrefetchEvents] finished, spawn_events queue size %d", spawn_events->queue.size());
	}
	void leaving(size_t dropped)
	{
		if (spawn_antifreeze_debug && dropped)
			Msg("[ProcessPrefetchEvents] level closing: a batch of %u spawn events in flight dropped", u32(dropped));
		if (spawn_antifreeze_debug) Msg("[ProcessPrefetchEvents] closeSignal received, destroying thread");
	}
};

#endif
