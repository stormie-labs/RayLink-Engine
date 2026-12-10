#include "stdafx.h"
#include "xrSheduler.h"
#include "xr_object.h"
#include "IGame_Level.h"

#include "../xrCore/profiler.h"
#include "sheduler_viewers.h" // Anomaly Coop
#include "../xrCoop/coop_viewers.h" // Anomaly Coop: the rule (pure code, tests/test_viewers.cpp)

#include <atomic> // Anomaly Coop

float psShedulerCurrent = 10.f;
float psShedulerTarget = 10.f;
const float psShedulerReaction = 0.1f;

//-------------------------------------------------------------------------------------
// Anomaly Coop: viewers of the scheduler (sheduler_viewers.h). Empty = stock, bit for bit.
namespace shedule_viewers
{
namespace
{
struct List
{
	coop::viewers::Point pos[coop::viewers::kMaxViewers];
	float range = 0.f;
	float frame_radius = 0.f;
	std::atomic<u32> stamp_ms{0};
	std::atomic<u32> count{0};
};
List g_list;
std::atomic<u64> g_scale_queries{0};
std::atomic<u64> g_scale_boosted{0};
std::atomic<u64> g_frame_queries{0};
std::atomic<u64> g_frame_boosted{0};

coop::viewers::Point point_of(const Fvector& v) { return coop::viewers::Point{v.x, v.y, v.z}; }

// Positions in the list now: 0 when it is empty or nobody has refreshed it for a second (the writer is gone).
u32 current()
{
	const u32 n = g_list.count.load(std::memory_order_acquire);
	if (!n)
		return 0;
	return coop::viewers::fresh(Device.dwTimeGlobal, g_list.stamp_ms.load(std::memory_order_relaxed)) ? n : 0;
}
} // namespace

void set(const Fvector* positions, u32 count, float range, float frame_radius)
{
	if (!positions || !count || !(range > 0.f))
	{
		clear();
		return;
	}
	if (count > coop::viewers::kMaxViewers)
		count = coop::viewers::kMaxViewers;
	g_list.count.store(0, std::memory_order_release); // hidden from the readers while it is rewritten
	for (u32 i = 0; i < count; ++i)
		g_list.pos[i] = point_of(positions[i]);
	g_list.range = range;
	g_list.frame_radius = coop::viewers::frame_radius(range, frame_radius);
	g_list.stamp_ms.store(Device.dwTimeGlobal, std::memory_order_relaxed);
	g_list.count.store(count, std::memory_order_release);
}

void clear() { g_list.count.store(0, std::memory_order_release); }

float nearest_distance(const Fvector& at)
{
	const float camera = Device.vCameraPosition.distance_to(at); // the stock distance
	const u32 n = current();
	if (!n)
		return camera;
	g_scale_queries.fetch_add(1, std::memory_order_relaxed);
	const float best = coop::viewers::nearest_distance(camera, g_list.pos, n, point_of(at), g_list.range);
	if (best < camera)
		g_scale_boosted.fetch_add(1, std::memory_order_relaxed);
	return best;
}

bool frame_update(const Fvector& at)
{
	const u32 n = current();
	if (!n)
		return false;
	g_frame_queries.fetch_add(1, std::memory_order_relaxed);
	if (!coop::viewers::within(g_list.pos, n, point_of(at), g_list.frame_radius))
		return false;
	if (Device.vCameraPosition.distance_to_sqr(at) >= CROW_RADIUS * CROW_RADIUS)
		g_frame_boosted.fetch_add(1, std::memory_order_relaxed); // the camera's own circle would not have done it
	return true;
}

Stats stats()
{
	Stats s;
	s.viewers = current();
	s.range = g_list.range;
	s.frame_radius = g_list.frame_radius;
	s.scale_queries = g_scale_queries.load(std::memory_order_relaxed);
	s.scale_boosted = g_scale_boosted.load(std::memory_order_relaxed);
	s.frame_queries = g_frame_queries.load(std::memory_order_relaxed);
	s.frame_boosted = g_frame_boosted.load(std::memory_order_relaxed);
	return s;
}
} // namespace shedule_viewers

//-------------------------------------------------------------------------------------
void CSheduler::Initialize()
{
	m_current_step_obj = NULL;
	m_processing_now = false;
	m_processing_nowRT = false;
	m_bTerminating = false;
}

void CSheduler::Destroy()
{
	m_bTerminating = true;
	internal_Registration();

	{
		xrSRWLockGuard g(ItemsLock);
		for (u32 it = 0; it < Items.size(); it++)
		{
			if (0 == Items[it].Object)
			{
				Items.erase(Items.begin() + it);
				it--;
			}
		}
	}
	
#ifdef DEBUG
    if (!Items.empty())
    {
        string1024 _objects;
        _objects[0] = 0;

        Msg("! Sheduler work-list is not empty");
        for (u32 it = 0; it < Items.size(); it++)
            Msg("%s", Items[it].Object->shedule_Name().c_str());
    }
#endif // DEBUG

	ItemsRT.clear();

	{
		xrSRWLockGuard g(ItemsLock);
		Items.clear();
	}
	
	Registration.clear();
}

void CSheduler::internal_Registration()
{
	xr_unordered_flat_map<ISheduled*, u32> final_states;
	final_states.reserve(Registration.size());

	// Get latest state of sheduled object
	for (u32 it = 0; it < Registration.size(); it++)
	{
		ItemReg& R = Registration[it];
		final_states[R.Object] = it;
	}

	for (const auto& [object, it] : final_states)
	{
		ItemReg& R = Registration[it];
		if (R.OP)
			internal_Register(R.Object, R.RT);
		else
			internal_Unregister(R.Object, R.RT);
	}

	Registration.clear();
}

void CSheduler::internal_Register(ISheduled* O, BOOL RT)
{
	VERIFY(!O->shedule.b_locked);
	if (RT)
	{
		// Fill item structure
		Item TNext;
		TNext.dwTimeForExecute = Device.dwTimeGlobal;
		TNext.dwTimeOfLastExecute = Device.dwTimeGlobal;
		TNext.Object = O;
		TNext.scheduled_name = O->shedule_Name();
		O->shedule.b_RT = TRUE;

		ItemsRT.push_back(std::move(TNext));
	}
	else
	{
		// Fill item structure
		Item TNext;
		TNext.dwTimeForExecute = Device.dwTimeGlobal;
		TNext.dwTimeOfLastExecute = Device.dwTimeGlobal;
		TNext.Object = O;
		TNext.scheduled_name = O->shedule_Name();
		O->shedule.b_RT = FALSE;

		// Insert into priority Queue
		Push(std::move(TNext));
	}
}

bool CSheduler::internal_Unregister(ISheduled* O, BOOL RT, bool warn_on_not_found)
{
	//the object may be already dead
	//VERIFY (!O->shedule.b_locked) ;
	if (RT)
	{
		for (u32 i = 0; i < ItemsRT.size(); i++)
		{
			if (ItemsRT[i].Object == O)
			{
				ItemsRT.erase(ItemsRT.begin() + i);
				return (true);
			}
		}
	}
	else
	{
		if (m_current_step_obj == O)
		{
			m_current_step_obj = NULL;
			return true;
		}

		xrSRWLockGuard g(ItemsLock);
		for (u32 i = 0; i < Items.size(); i++)
		{
			if (Items[i].Object == O)
			{
				Items[i].Object = NULL;
				return (true);
			}
		}
	}

#ifdef DEBUG
    if (warn_on_not_found)
        Msg("! scheduled object %s tries to unregister but is not registered", *O->shedule_Name());
#endif // DEBUG

	return (false);
}

#ifdef DEBUG
bool CSheduler::Registered(ISheduled* object) const
{
    u32 count = 0;
    typedef xr_vector<Item> ITEMS;

    {
        ITEMS::const_iterator I = ItemsRT.begin();
        ITEMS::const_iterator E = ItemsRT.end();
        for (; I != E; ++I)
            if ((*I).Object == object)
            {
                // Msg ("0x%8x found in RT",object);
                count = 1;
                break;
            }
    }
    {
        ITEMS::const_iterator I = Items.begin();
        ITEMS::const_iterator E = Items.end();
        for (; I != E; ++I)
            if ((*I).Object == object)
            {
                // Msg ("0x%8x found in non-RT",object);
                VERIFY(!count);
                count = 1;
                break;
            }
    }

    {
        ITEMS::const_iterator I = ItemsProcessed.begin();
        ITEMS::const_iterator E = ItemsProcessed.end();
        for (; I != E; ++I)
            if ((*I).Object == object)
            {
                // Msg ("0x%8x found in process items",object);
                VERIFY(!count);
                count = 1;
                break;
            }
    }

    typedef xr_vector<ItemReg> ITEMS_REG;
    ITEMS_REG::const_iterator I = Registration.begin();
    ITEMS_REG::const_iterator E = Registration.end();
    for (; I != E; ++I)
    {
        if ((*I).Object == object)
        {
            if ((*I).OP)
            {
                // Msg ("0x%8x found in registration on register",object);
                VERIFY(!count);
                ++count;
            }
            else
            {
                // Msg ("0x%8x found in registration on UNregister",object);
                VERIFY(count == 1);
                --count;
            }
        }
    }

    if (!count && (m_current_step_obj == object))
    {
        VERIFY2(m_processing_now, "trying to unregister self unregistering object while not processing now");
        count = 1;
    }
    VERIFY(!count || (count == 1));
    return (count == 1);
}
#endif // DEBUG

void CSheduler::Register(ISheduled* A, BOOL RT)
{
#ifdef DEBUG
	VERIFY(!Registered(A));
#endif
	ItemReg R;
	R.OP = TRUE;
	R.RT = RT;
	R.Object = A;
	R.Object->shedule.b_RT = RT;

	Registration.push_back(std::move(R));
}

void CSheduler::Unregister(ISheduled* A)
{
#ifdef DEBUG
	VERIFY(Registered(A));
#endif

	// wait until done with m_current_step_obj
	if (m_current_step_obj == A)
	{
		// Loop until the worker releases the object
        xrSpinWait w;
		while (m_current_step_obj == A)
		{
            w();
		}
	}

	if (!( (!A->shedule.b_RT && m_processing_now) || (A->shedule.b_RT && m_processing_nowRT) ))
	{
		if (internal_Unregister(A, A->shedule.b_RT, false))
			return;
	}

	ItemReg R;
	R.OP = FALSE;
	R.RT = A->shedule.b_RT;
	R.Object = A;

	Registration.push_back(std::move(R));
}

void CSheduler::EnsureOrder(ISheduled* Before, ISheduled* After)
{
	VERIFY(Before->shedule.b_RT && After->shedule.b_RT);

	for (u32 i = 0; i < ItemsRT.size(); i++)
	{
		if (ItemsRT[i].Object == After)
		{
			Item A = ItemsRT[i];
			ItemsRT.erase(ItemsRT.begin() + i);
			ItemsRT.push_back(std::move(A));
			return;
		}
	}
}

void CSheduler::PushImpl(Item& I)
{
	Items.push_back(I);
	std::push_heap(Items.begin(), Items.end());
}

void CSheduler::PushImpl(Item&& I)
{
	Items.push_back(std::move(I));
	std::push_heap(Items.begin(), Items.end());
}

void CSheduler::Push(Item& I)
{
	xrSRWLockGuard g(ItemsLock);
	PushImpl(I);
}

void CSheduler::Push(Item&& I)
{
	xrSRWLockGuard g(ItemsLock);
	PushImpl(std::move(I));
}

void CSheduler::PopImpl()
{
	std::pop_heap(Items.begin(), Items.end());
	Items.pop_back();
}

void CSheduler::Pop()
{
	xrSRWLockGuard g(ItemsLock);
	PopImpl();
}

int SchedulerBatchSize = 256;
BOOL SchedulerLog = FALSE;
BOOL SchedulerHeavyBackoff = FALSE;
BOOL SchedulerFairness = FALSE;
void (*g_sheduled_update_hook)(LPCSTR name) = nullptr;
extern ENGINE_API IGame_Level* g_pGameLevel;

namespace
{
struct SchedulerCostStats
{
	u32 updates = 0, predicted_updates = 0;
	u32 percentage_samples = 0;
	u64 predicted_ticks = 0, measured_ticks = 0, absolute_error_ticks = 0, max_error_ticks = 0;
	double absolute_percentage_error = 0.0;

	void Observe(u64& prediction, u64 elapsed_ticks)
	{
		++updates;
		const u64 sample = (std::max)(u64(1), elapsed_ticks);
		if (prediction)
		{
			const u64 error = prediction > sample ? prediction - sample : sample - prediction;
			++predicted_updates;
			predicted_ticks += prediction;
			measured_ticks += sample;
			absolute_error_ticks += error;
			if (sample)
			{
				absolute_percentage_error += 100.0 * double(error) / double(sample);
				++percentage_samples;
			}
			max_error_ticks = (std::max)(max_error_ticks, error);
		}
		prediction = prediction ? (3 * prediction + sample) / 4 : sample;
	}

	void Report(LPCSTR lane, u32 max_lateness_ms) const
	{
		if (!updates)
			return;
		const double ms_per_tick = 1000.0 / double(CPU::qpc_freq);
		if (percentage_samples)
			Msg("* [Scheduler shadow] %s: %u predicted / %u updated, predicted %.3f ms, actual %.3f ms, "
			    "absolute error %.3f ms (max %.3f ms), MAPE %.1f%%, overdue %u ms",
			    lane, predicted_updates, updates, predicted_ticks * ms_per_tick, measured_ticks * ms_per_tick,
			    absolute_error_ticks * ms_per_tick, max_error_ticks * ms_per_tick,
			    absolute_percentage_error / double(percentage_samples), max_lateness_ms);
		else
			Msg("* [Scheduler shadow] %s: %u predicted / %u updated, predicted %.3f ms, actual %.3f ms, "
			    "absolute error %.3f ms (max %.3f ms), MAPE n/a, overdue %u ms",
			    lane, predicted_updates, updates, predicted_ticks * ms_per_tick, measured_ticks * ms_per_tick,
			    absolute_error_ticks * ms_per_tick, max_error_ticks * ms_per_tick, max_lateness_ms);
	}
};
}

void CSheduler::ProcessStep()
{
	// Normal priority
	u32 dwTime = Device.dwTimeGlobal;
	const bool predict_cost = SchedulerLog != FALSE;
	const u64 step_t0 = predict_cost ? CPU::QPC() : 0;
	static xr_vector<Item> ItemsBatch;
	ItemsBatch.clear();
	u32 ItemsCount = 0;
	u32 due_selected = 0;
	u32 due_pending = 0;
	float target = psShedulerTarget;

    u32 batchSize = g_pGameLevel && g_pGameLevel->schedulerFlush ? 65536 : SchedulerBatchSize;

	{
		xrSRWLockGuard g(ItemsLock);
		ItemsCount = static_cast<u32>(Items.size());
		while (!Items.empty() && Top().dwTimeForExecute < dwTime && ItemsBatch.size() < batchSize)
		{
			// Optional: Also stop collecting if we are already out of time
			// (Prevents grabbing items we won't even touch)
			if (Device.dwPrecacheFrame == 0 && CPU::QPC() > cycles_limit)
				break;

			// Add item to batch
			Item& T = Top();
			if (predict_cost)
				++due_selected;
			if (T.Object && T.Object->shedule_Needed())
			{
				ItemsBatch.push_back(std::move(T));
			}	
			PopImpl();
		}
	}

	if (ItemsBatch.empty())
	{
		// always try to decrease target
		psShedulerTarget -= psShedulerReaction;
		return;
	}

	if (SchedulerFairness != FALSE && ItemsBatch.size() > 1)
	{
		std::stable_sort(ItemsBatch.begin(), ItemsBatch.end(),
			[](const Item& left, const Item& right)
			{
				if (left.Object == NULL)
					return false;
				if (right.Object == NULL)
					return true;
				return left.dwTimeOfLastExecute < right.dwTimeOfLastExecute;
			});
	}

	static xr_vector<Item> ItemsProcessed;
	ItemsProcessed.clear();
	SchedulerCostStats cost_stats;
	u32 max_lateness_ms = 0;
	int i = 0;
	{
		for (i = 0; i < ItemsBatch.size(); ++i)
		{
			// Stop if about to exit
			if (m_bTerminating)
				break;

			// Stop if really underestimated the cost of batch, check every 8th item
			if ((i % 8) == 0 && Device.dwPrecacheFrame == 0 && CPU::QPC() > cycles_limit)
			{
				psShedulerTarget += (psShedulerReaction * 3);
				break;
			}

			Item& T = ItemsBatch[i];
			if (!T.Object)
				continue;
			m_current_step_obj = T.Object;

			// Update
			u32 Elapsed = dwTime - T.dwTimeOfLastExecute;

			// Calc next update interval
			u32 dwMin = _max(u32(30), T.Object->shedule.t_min);
			u32 dwMax = (1000 + T.Object->shedule.t_max) / 2;
			float scale = T.Object->shedule_Scale();
			u32 dwUpdate = dwMin + iFloor(float(dwMax - dwMin) * scale);
			clamp(dwUpdate, u32(_max(dwMin, u32(20))), dwMax);

			const bool gather_stats = g_bEnableStatGather != FALSE;
			const bool heavy_backoff = SchedulerHeavyBackoff != FALSE;
			const u64 t0 = gather_stats || predict_cost || heavy_backoff ? CPU::QPC() : 0;
			if (g_sheduled_update_hook)
				g_sheduled_update_hook(T.scheduled_name.c_str());
			T.Object->shedule_Update(clampr(Elapsed, u32(1), u32(_max(u32(T.Object->shedule.t_max), u32(1000)))));
			if (g_sheduled_update_hook)
				g_sheduled_update_hook(nullptr);
			// A long one to the log (stat_frame_pacing): which object
			const u64 elapsed_ticks = t0 ? CPU::QPC() - t0 : 0;
			if (gather_stats)
			{
				const double ms = double(elapsed_ticks) * 1000.0 / double(CPU::qpc_freq);
				if (ms > 20.0)
					Msg("* [Scheduler] %.1f ms: %s", ms, T.scheduled_name.c_str());
			}

			// Fill item structure
			Item TNext;
			TNext.dwTimeOfLastExecute = dwTime;
			TNext.Object = T.Object;
			TNext.scheduled_name = T.Object->shedule_Name();
			if (heavy_backoff)
			{
				TNext.backoff = T.backoff;
				const double actual_cost_us = CPU::qpc_freq
					? double(elapsed_ticks) * 1000000.0 / double(CPU::qpc_freq) : 0.0;
				const u32 clamped_cost_us = actual_cost_us >= double(u32(-1))
					? u32(-1) : static_cast<u32>(actual_cost_us);
				dwUpdate = scheduler_backoff::adjust_interval(
					TNext.backoff, true, clamped_cost_us, dwUpdate, dwMin, dwMax);
			}
			TNext.dwTimeForExecute = dwTime + dwUpdate;
			if (predict_cost || heavy_backoff)
			{
				TNext.predicted_update_ticks = T.predicted_update_ticks;
				cost_stats.Observe(TNext.predicted_update_ticks, elapsed_ticks);
			}
			if (predict_cost)
			{
				max_lateness_ms = (std::max)(max_lateness_ms, dwTime - T.dwTimeForExecute);
			}
			ItemsProcessed.push_back(std::move(TNext));

			m_current_step_obj = NULL;
		}
	}

	const u32 batch_count = static_cast<u32>(ItemsBatch.size());
	const u32 processed_count = static_cast<u32>(ItemsProcessed.size());
	const u32 deferred_count = batch_count - static_cast<u32>(i);

	// Reinsertion
	{
		// Strategy
		// Rule of thumb: if k < n / log2(n), push_heap is faster. With default batch size of 128 its always faster, start choosing only with 256
		// Otherwise, dump and heapify
		// For n=3000, log2(n) is ~11.5. n/11.5 is ~260.
		// We use a simple approximation: n >> 4 (which is n / 16) for a conservative safety margin.
		u32 k = ItemsProcessed.size() + (ItemsBatch.size() - i);
		u32 n = Items.size();

		xrSRWLockGuard g(ItemsLock);

		if (k < 256 || k < (n >> 4))
		{
			// Push finished
			for (auto& T : ItemsProcessed)
			{
				if (T.Object)
					PushImpl(std::move(T));
			}

			// Push unprocessed
			for (int j = i; j < ItemsBatch.size(); ++j)
			{
				if (ItemsBatch[j].Object)
					PushImpl(std::move(ItemsBatch[j]));
			}
		}
		else
		{
			// Push finished
			for (auto& T : ItemsProcessed)
			{
				if (T.Object)
					Items.push_back(std::move(T));
			}

			// Push unprocessed
			for (int j = i; j < ItemsBatch.size(); ++j)
			{
				if (ItemsBatch[j].Object)
					Items.push_back(std::move(ItemsBatch[j]));
			}

			// Heapify
			std::make_heap(Items.begin(), Items.end());
		}

		if (predict_cost && !Items.empty() && Top().dwTimeForExecute < dwTime)
			due_pending = 1;
		ItemsProcessed.clear();
	}

	if (predict_cost)
	{
		const double elapsed_ms = double(CPU::QPC() - step_t0) * 1000.0 / double(CPU::qpc_freq);
		const double budget_ms = double(cycles_limit - cycles_start) * 1000.0 / double(CPU::qpc_freq);
		Msg("Sheduler: cycles_start[%llu] cycles_limit[%llu] qpc_freq[%llu] Target[%f] psShedulerReaction[%f] NewTarget[%f] ItemsCount[%u] ItemsBatch[%u] ItemsActuallyProcessed[%u] dueSelected[%u] deferred[%u] duePendingAfter[%u] budgetMs[%.3f] stepMs[%.3f]",
			cycles_start,
			cycles_limit,
			CPU::qpc_freq,
			target,
			psShedulerReaction,
			psShedulerTarget,
			ItemsCount,
			batch_count,
			processed_count,
			due_selected,
			deferred_count,
			due_pending,
			budget_ms,
			elapsed_ms);
		cost_stats.Report("normal", max_lateness_ms);
	}
	
	// always try to decrease target
	psShedulerTarget -= psShedulerReaction;
}

// A long one to the log (stat_frame_pacing)
void CSheduler::internal_Registration_timed()
{
	const u64 t0 = g_bEnableStatGather ? CPU::QPC() : 0;
	internal_Registration();
	if (t0)
	{
		const double ms = double(CPU::QPC() - t0) * 1000.0 / double(CPU::qpc_freq);
		if (ms > 20.0)
			Msg("* [Scheduler] %.1f ms: registration", ms);
	}
}

void CSheduler::UpdateInit()
{
	PROF_EVENT();
	R_ASSERT(Device.Statistic);
	// Initialize
	Device.Statistic->Sheduler.Begin();
	internal_Registration_timed();
}

void CSheduler::UpdateRT()
{
	PROF_EVENT();

	// Realtime priority
	m_processing_nowRT = true;
	u32 dwTime = Device.dwTimeGlobal;
	const bool predict_cost = SchedulerLog != FALSE;
	SchedulerCostStats cost_stats;
	for (u32 it = 0; it < ItemsRT.size(); it++)
	{
		Item& T = ItemsRT[it];
		R_ASSERT(T.Object);
		if (!T.Object->shedule_Needed())
		{
			T.dwTimeOfLastExecute = dwTime;
			continue;
		}

		u32 Elapsed = dwTime - T.dwTimeOfLastExecute;
#ifdef DEBUG
		VERIFY(T.Object->dbg_startframe != Device.dwFrame);
		T.Object->dbg_startframe = Device.dwFrame;
#endif
		const bool gather_stats = g_bEnableStatGather != FALSE;
		const u64 t0 = gather_stats || predict_cost ? CPU::QPC() : 0;
		T.Object->shedule_Update(Elapsed);
		const u64 elapsed_ticks = t0 ? CPU::QPC() - t0 : 0;
		if (gather_stats)
		{
			const double ms = double(elapsed_ticks) * 1000.0 / double(CPU::qpc_freq);
			if (ms > 20.0)
				Msg("* [Scheduler] %.1f ms: %s (realtime)", ms, T.scheduled_name.c_str());
		}
		if (predict_cost)
			cost_stats.Observe(T.predicted_update_ticks, elapsed_ticks);
		T.dwTimeOfLastExecute = dwTime;
	}
	m_processing_nowRT = false;
	if (predict_cost)
		cost_stats.Report("realtime", 0);
}

void CSheduler::UpdateDeferred()
{
	PROF_EVENT();

	cycles_start = CPU::QPC();
	cycles_limit = CPU::qpc_freq * u64(iCeil(psShedulerCurrent)) / 1000ull + cycles_start;

	// Normal (sheduled)
	m_processing_now = true;
	ProcessStep();
	m_processing_now = false;
}

void CSheduler::UpdateFinalize()
{
	PROF_EVENT();

	clamp(psShedulerTarget, 3.f, 66.f);
	psShedulerCurrent = 0.9f * psShedulerCurrent + 0.1f * psShedulerTarget;
	Device.Statistic->fShedulerLoad = psShedulerCurrent;

	// Finalize
	internal_Registration_timed();
	Device.Statistic->Sheduler.End();
}

void CSheduler::Update()
{
	PROF_EVENT();

	UpdateInit();
	UpdateRT();
	UpdateDeferred();
	UpdateFinalize();
}
