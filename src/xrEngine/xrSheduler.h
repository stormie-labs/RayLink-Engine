#pragma once

#include "ISheduled.h"
#include "scheduler_backoff_policy.h"

// Called around each scheduled object's update (its name, then nullptr): stat_lua_sample's "scheduled objects"
ENGINE_API extern void (*g_sheduled_update_hook)(LPCSTR name);

class ENGINE_API CSheduler
{
private:
	struct Item
	{
		shared_str scheduled_name;
		u32 dwTimeForExecute;
		u32 dwTimeOfLastExecute;
		ISheduled* Object;
		u64 predicted_update_ticks = 0;
		scheduler_backoff::State backoff;

		IC bool operator <(Item& I)
		{
			return dwTimeForExecute > I.dwTimeForExecute;
		}
	};

	struct ItemReg
	{
		BOOL OP;
		BOOL RT;
		ISheduled* Object;
	};

private:
	xr_vector<Item> ItemsRT;
	xr_vector<Item> Items;
	xr_vector<ItemReg> Registration;

	xrSRWLock ItemsLock;

	volatile ISheduled* m_current_step_obj;

	bool m_processing_now;
	bool m_processing_nowRT;

	IC void PushImpl(Item& I);
	IC void PushImpl(Item&& I);
	IC void Push(Item& I);
	IC void Push(Item&& I);
	IC void Pop();
	IC void PopImpl();
	IC Item& Top()
	{
		return Items.front();
	}

	void internal_Register(ISheduled* A, BOOL RT = FALSE);
	bool internal_Unregister(ISheduled* A, BOOL RT, bool warn_on_not_found = true);
	void internal_Registration();
	void internal_Registration_timed();
public:
	u64 cycles_start;
	u64 cycles_limit;
	volatile bool m_bTerminating;
public:
	void ProcessStep();
	void Process();

	void UpdateInit();
	void UpdateRT();
	void UpdateDeferred();
	void UpdateFinalize();
	void Update();

#ifdef DEBUG
    bool Registered(ISheduled* object) const;
#endif // DEBUG
	void Register(ISheduled* A, BOOL RT = FALSE);
	void Unregister(ISheduled* A);
	void EnsureOrder(ISheduled* Before, ISheduled* After);

	void Initialize();
	void Destroy();
};
