////////////////////////////////////////////////////////////////////////////
//	Modified by Axel DominatoR
//	Last updated: 13/08/2015
////////////////////////////////////////////////////////////////////////////

#include "pch_script.h"
#include "inventory.h"
#include "actor.h"
#include "CustomOutfit.h"
#include "trade.h"
#include "weapon.h"

#include "ui/UIInventoryUtilities.h"
#include "ui/UIActorMenu.h"

#include "eatable_item.h"
#include "script_engine.h"
#include "xrmessages.h"
#include "xr_level_controller.h"
#include "level.h"
#include "ai_space.h"
#include "entitycondition.h"
#include "game_base_space.h"
#include "uigamecustom.h"
#include "clsid_game.h"
#include "static_cast_checked.hpp"
#include "player_hud.h"
#include "PDA.h"
#include "coop/coop_requests.h" // coop: lua_mirror (a client's hands after the destroy of what it held)

using namespace InventoryUtilities;
//Alundaio
#include "../../xrServerEntities/script_engine.h"

//-Alundaio

// what to block
u16 INV_STATE_LADDER = (1 << INV_SLOT_3 | 1 << BINOCULAR_SLOT);
u16 INV_STATE_CAR = INV_STATE_LADDER;
u16 INV_STATE_BLOCK_ALL = 0xffff;
u16 INV_STATE_INV_WND = INV_STATE_BLOCK_ALL;
u16 INV_STATE_BUY_MENU = INV_STATE_BLOCK_ALL;

CInventorySlot::CInventorySlot()
{
	m_pIItem = NULL;
	m_bAct = true;
	m_bPersistent = false;
}

CInventorySlot::~CInventorySlot()
{
}

bool CInventorySlot::CanBeActivated() const
{
	return (m_bAct);
};

CInventory::CInventory()
{
	m_fMaxWeight = pSettings->r_float("inventory", "max_weight");
	m_iActiveSlot = NO_ACTIVE_SLOT;
	m_iNextActiveSlot = NO_ACTIVE_SLOT;
	m_iPrevActiveSlot = NO_ACTIVE_SLOT;

	//Alundaio: Dynamically create as many slots as we may define in system.ltx
	string256 slot_persistent;
	string256 slot_active;
	xr_strcpy(slot_persistent, "slot_persistent_1");
	xr_strcpy(slot_active, "slot_active_1");

	u16 k = 1;
	while (pSettings->line_exist("inventory", slot_persistent) && pSettings->line_exist("inventory", slot_active))
	{
		m_last_slot = k;

		m_slots.resize(k + 1); //slot+1 because [0] is the inactive slot

		m_slots[k].m_bPersistent = !!pSettings->r_bool("inventory", slot_persistent);
		m_slots[k].m_bAct = !!pSettings->r_bool("inventory", slot_active);

		k++;

		xr_sprintf(slot_persistent, "%s%d", "slot_persistent_", k);
		xr_sprintf(slot_active, "%s%d", "slot_active_", k);
	}

	m_blocked_slots.resize(k + 1);

	for (u16 i = 0; i <= k; ++i)
	{
		m_blocked_slots[i] = 0;
	}
	//-Alundaio

	m_bSlotsUseful = true;
	m_bBeltUseful = false;

	m_fTotalWeight = -1.f;
	m_dwModifyFrame = 0;
	m_next_drop_order = 1;
	m_next_drop_generation = 0;
	m_drop_last_frame = false;
	m_native_index_all_size = 0;
	m_weight_cache_valid = false;

	InitPriorityGroupsForQSwitch();
	m_next_item_iteration_time = 0;
	m_change_after_deactivate = false;
}

void CInventory::RebuildNativeItemIndexes()
{
	m_items_by_id.clear();
	m_items_by_section.clear();
	m_items_by_class.clear();
	m_items_by_slot.clear();
	m_items_by_belt.clear();
	m_items_by_ruck.clear();

	for (PIItem item : m_all)
		IndexNativeItem(item);

	UpdatePlacementIndex(NULL);
	m_native_index_all_size = static_cast<u32>(m_all.size());
}

void CInventory::IndexNativeItem(PIItem item)
{
	if (!item)
		return;

	m_items_by_id[item->object().ID()] = item;
	m_items_by_section[item->object().cNameSect()].push_back(item);
	m_items_by_class[item->object().CLS_ID].push_back(item);
}

void CInventory::UnindexNativeItem(PIItem item)
{
	if (!item)
		return;

	const u16 object_id = item->object().ID();
	auto id = m_items_by_id.find(object_id);
	if (id != m_items_by_id.end() && id->second == item)
		m_items_by_id.erase(id);

	auto section = m_items_by_section.find(item->object().cNameSect());
	if (section != m_items_by_section.end())
	{
		auto candidate = std::find(section->second.begin(), section->second.end(), item);
		if (candidate != section->second.end())
			section->second.erase(candidate);
		if (section->second.empty())
			m_items_by_section.erase(section);
	}

	auto cls = m_items_by_class.find(item->object().CLS_ID);
	if (cls != m_items_by_class.end())
	{
		auto candidate = std::find(cls->second.begin(), cls->second.end(), item);
		if (candidate != cls->second.end())
			cls->second.erase(candidate);
		if (cls->second.empty())
			m_items_by_class.erase(cls);
	}

	UpdatePlacementIndex(NULL);
}

void CInventory::UpdatePlacementIndex(PIItem item)
{
	auto remove_item = [this](PIItem candidate)
	{
		for (u16 slot = FirstSlot(); slot <= LastSlot(); ++slot)
		{
			if (m_items_by_slot.find(slot) != m_items_by_slot.end() &&
				m_items_by_slot[slot] == candidate)
				m_items_by_slot.erase(slot);
		}

		auto belt = std::find(m_items_by_belt.begin(), m_items_by_belt.end(), candidate);
		if (belt != m_items_by_belt.end())
			m_items_by_belt.erase(belt);
		auto ruck = std::find(m_items_by_ruck.begin(), m_items_by_ruck.end(), candidate);
		if (ruck != m_items_by_ruck.end())
			m_items_by_ruck.erase(ruck);
	};

	if (item)
		remove_item(item);
	else
	{
		m_items_by_slot.clear();
		m_items_by_belt.clear();
		m_items_by_ruck.clear();
	}

	if (!item)
	{
		for (u16 slot = FirstSlot(); slot <= LastSlot(); ++slot)
		{
			if (m_slots[slot].m_pIItem)
				m_items_by_slot[slot] = m_slots[slot].m_pIItem;
		}
		for (PIItem belt_item : m_belt)
			if (std::find(m_items_by_belt.begin(), m_items_by_belt.end(), belt_item) == m_items_by_belt.end())
				m_items_by_belt.push_back(belt_item);
		for (PIItem ruck_item : m_ruck)
			if (std::find(m_items_by_ruck.begin(), m_items_by_ruck.end(), ruck_item) == m_items_by_ruck.end())
				m_items_by_ruck.push_back(ruck_item);
		return;
	}

	for (u16 slot = FirstSlot(); slot <= LastSlot(); ++slot)
	{
		if (m_slots[slot].m_pIItem == item)
		{
			m_items_by_slot[slot] = item;
			return;
		}
	}
	if (std::find(m_belt.begin(), m_belt.end(), item) != m_belt.end())
		m_items_by_belt.push_back(item);
	else if (std::find(m_ruck.begin(), m_ruck.end(), item) != m_ruck.end())
		m_items_by_ruck.push_back(item);
}

bool CInventory::NativeItemIndexesCurrent() const
{
	return m_native_index_all_size == static_cast<u32>(m_all.size());
}

CInventory::~CInventory()
{
	for (PIItem item : m_all)
	{
		if (item && item->m_pInventory == this)
			item->m_pInventory = NULL;
		if (item)
			item->m_inventory_list_order = 0;
	}
	m_pending_drop_items.clear();
	m_pending_drop_index.clear();
}

void CInventory::Clear()
{
	for (PIItem item : m_all)
	{
		if (item && item->m_pInventory == this)
			item->m_pInventory = NULL;
		if (item)
			item->m_inventory_list_order = 0;
	}
	m_pending_drop_items.clear();
	m_pending_drop_index.clear();
	m_all.clear();
	m_ruck.clear();
	m_belt.clear();
	m_items_by_id.clear();
	m_items_by_section.clear();
	m_items_by_class.clear();
	m_items_by_slot.clear();
	m_items_by_belt.clear();
	m_items_by_ruck.clear();
	m_item_weights.clear();
	m_dirty_weight_items.clear();
	m_weight_cache_valid = false;
	m_native_index_all_size = 0;

	for (u16 i = FirstSlot(); i <= LastSlot(); i++)
		m_slots[i].m_pIItem = NULL;

	m_pOwner = NULL;

	CalcTotalWeight();
	InvalidateState();
}

void CInventory::Take(CGameObject* pObj, bool bNotActivate, bool strict_placement)
{
	CInventoryItem* pIItem = smart_cast<CInventoryItem*>(pObj);
	VERIFY(pIItem);
	VERIFY(pIItem->m_pInventory==NULL);
	VERIFY(CanTakeItem(pIItem));

	pIItem->m_pInventory = this;
	pIItem->m_inventory_list_order = 0;
	pIItem->SetDropManual(FALSE);
	pIItem->AllowTrade();
	//if net_Import for pObj arrived then the pObj will pushed to CrPr list (correction prediction)
	//usually net_Import arrived for objects that not has a parent object..
	//for unknown reason net_Import arrived for object that has a parent, so correction prediction schema will crash
	Level().RemoveObject_From_4CrPr(pObj);

	m_all.push_back(pIItem);
	IndexNativeItem(pIItem);
	m_native_index_all_size = static_cast<u32>(m_all.size());
	m_item_weights[pIItem] = pIItem->Weight();
	m_weight_cache_valid = m_weight_cache_valid && m_fTotalWeight >= 0.f;
	if (m_weight_cache_valid)
		m_fTotalWeight += pIItem->Weight();

	if (!strict_placement)
		pIItem->m_ItemCurrPlace.type = eItemPlaceUndefined;

	bool result = false;
	switch (pIItem->m_ItemCurrPlace.type)
	{
	case eItemPlaceBelt:
		result = Belt(pIItem, strict_placement);
		if (!result)
			pIItem->m_ItemCurrPlace.type = eItemPlaceUndefined;
#ifdef DEBUG
		if(!result) 
			Msg("cant put in belt item %s", *pIItem->object().cName());
#endif

		break;
	case eItemPlaceRuck:
		result = Ruck(pIItem, strict_placement);
		if (!result)
			pIItem->m_ItemCurrPlace.type = eItemPlaceUndefined;
#ifdef DEBUG
		if(!result) 
			Msg("cant put in ruck item %s", *pIItem->object().cName());
#endif

		break;
	case eItemPlaceSlot:
		result = Slot(pIItem->m_ItemCurrPlace.slot_id, pIItem, bNotActivate, strict_placement);
		if (!result)
			pIItem->m_ItemCurrPlace.type = eItemPlaceUndefined;
#ifdef DEBUG
		if(!result) 
			Msg("cant slot in slot item %s", *pIItem->object().cName());
#endif
		break;
	}

	if (pIItem->CurrPlace() == eItemPlaceUndefined)
	{
		if (!pIItem->RuckDefault())
		{
			if (CanPutInSlot(pIItem, pIItem->BaseSlot()))
			{
				result = Slot(pIItem->BaseSlot(), pIItem, bNotActivate, strict_placement);
				VERIFY(result);
			}
			else if (CanPutInBelt(pIItem))
			{
				result = Belt(pIItem, strict_placement);
				VERIFY(result);
			}
			else
			{
				result = Ruck(pIItem, strict_placement);
				VERIFY(result);
			}
		}
		else
		{
			result = Ruck(pIItem, strict_placement);
			VERIFY(result);
		}
	}

	m_pOwner->OnItemTake(pIItem);

	CalcTotalWeight();
	InvalidateState();

	pIItem->object().processing_deactivate();
	VERIFY(pIItem->CurrPlace() != eItemPlaceUndefined);


	if (CurrentGameUI())
	{
		CObject* pActor_owner = smart_cast<CObject*>(m_pOwner);

		if (Level().CurrentViewEntity() == pActor_owner)
		{
			CurrentGameUI()->OnInventoryAction(pIItem, GE_OWNERSHIP_TAKE);
		}
		else if (CurrentGameUI()->GetActorMenu().GetMenuMode() == mmDeadBodySearch)
		{
			if (m_pOwner == CurrentGameUI()->GetActorMenu().GetPartner())
				CurrentGameUI()->OnInventoryAction(pIItem, GE_OWNERSHIP_TAKE);
		}
	};
}

bool CInventory::DropItem(CGameObject* pObj, bool just_before_destroy, bool dont_create_shell)
{
	CInventoryItem* pIItem = smart_cast<CInventoryItem*>(pObj);
	VERIFY(pIItem);
	VERIFY(pIItem->m_pInventory);
	VERIFY(pIItem->m_pInventory==this);
	VERIFY(pIItem->m_ItemCurrPlace.type!=eItemPlaceUndefined);

	ForgetDropTaskItem(pIItem);
	pIItem->object().processing_activate();

	switch (pIItem->CurrPlace())
	{
	case eItemPlaceBelt:
		{
			VERIFY(InBelt(pIItem));
			TIItemContainer::iterator temp_iter = std::find(m_belt.begin(), m_belt.end(), pIItem);
			if (temp_iter != m_belt.end())
			{
				m_belt.erase(temp_iter);
			}
			else
			{
				Msg("! ERROR: CInventory::Drop item not found in belt...");
			}
			pIItem->object().processing_deactivate();
		}
		break;
	case eItemPlaceRuck:
		{
			VERIFY(InRuck(pIItem));
			TIItemContainer::iterator temp_iter = std::find(m_ruck.begin(), m_ruck.end(), pIItem);
			if (temp_iter != m_ruck.end())
			{
				m_ruck.erase(temp_iter);
			}
			else
			{
				Msg("! ERROR: CInventory::Drop item not found in ruck...");
			}
		}
		break;
	case eItemPlaceSlot:
		{
			VERIFY(InSlot(pIItem));
			if (m_iActiveSlot == pIItem->CurrSlot())
			{
				CActor* pActor = smart_cast<CActor*>(m_pOwner);
				if (!pActor || pActor->g_Alive())
				{
					if (just_before_destroy)
					{
#ifdef DEBUG
						Msg("---DropItem activating slot [-1], forced, Frame[%d]", Device.dwFrame);
#endif // #ifdef DEBUG
						// coop: a client's script that releases the thing in its hands and then draws another slot
						// (a quick melee script: release the hit's item, 20 ms later activate_slot(the weapon)) meets the
						// destroy a round trip later than in single player, where it is done before that activate_slot. The
						// forced "no slot" below would throw the slot it had asked for away and leave the hands empty. On a
						// client the slot asked for is drawn once the item is gone, as in single player.
						const u16 asked = coop::requests::lua_mirror() ? GetNextActiveSlot() : NO_ACTIVE_SLOT;
						Activate(NO_ACTIVE_SLOT, true);
						if (asked != NO_ACTIVE_SLOT && asked != pIItem->CurrSlot())
							Activate(asked);
					}
					else
					{
#ifdef DEBUG
						Msg("---DropItem activating slot [-1], Frame[%d]", Device.dwFrame);
#endif // #ifdef DEBUG
						Activate(NO_ACTIVE_SLOT);
					}
				}
			}
			m_slots[pIItem->CurrSlot()].m_pIItem = NULL;
			pIItem->object().processing_deactivate();
		}
		break;
	default:
		NODEFAULT;
	};
	TIItemContainer::iterator it = std::find(m_all.begin(), m_all.end(), pIItem);
	if (it != m_all.end())
		m_all.erase(it);
	else
		Msg("! CInventory::Drop item not found in inventory!!!");
	UnindexNativeItem(pIItem);
	m_native_index_all_size = static_cast<u32>(m_all.size());
	auto weight = m_item_weights.find(pIItem);
	if (m_weight_cache_valid && weight != m_item_weights.end())
		m_fTotalWeight -= weight->second;
	m_item_weights.erase(pIItem);
	m_dirty_weight_items.erase(pIItem);

	pIItem->m_pInventory = NULL;
	pIItem->m_inventory_list_order = 0;


	m_pOwner->OnItemDrop(smart_cast<CInventoryItem*>(pObj), just_before_destroy);

	CalcTotalWeight();
	InvalidateState();
	m_drop_last_frame = true;

	if (CurrentGameUI())
	{
		CObject* pActor_owner = smart_cast<CObject*>(m_pOwner);

		if (Level().CurrentViewEntity() == pActor_owner)
			CurrentGameUI()->OnInventoryAction(pIItem, GE_OWNERSHIP_REJECT);
	};
	if (smart_cast<CWeapon*>(pObj))
	{
		Fvector dir = Actor()->Direction();
		dir.y = sin(-45.f * PI / 180.f);
		dir.normalize();
		smart_cast<CWeapon*>(pObj)->SetActivationSpeedOverride(dir.mul(7));
		pObj->H_SetParent(nullptr, dont_create_shell);
	}
	else
		pObj->H_SetParent(nullptr, dont_create_shell);
	return true;
}

//положить вещь в слот
bool CInventory::Slot(u16 slot_id, PIItem pIItem, bool bNotActivate, bool strict_placement)
{
	VERIFY(pIItem);

	if (slot_id == NO_ACTIVE_SLOT || ItemFromSlot(slot_id) == pIItem)
		return false;

	if (!IsGameTypeSingle())
	{
		u16 real_parent = pIItem->object().H_Parent() ? pIItem->object().H_Parent()->ID() : u16(-1);
		if (GetOwner()->object_id() != real_parent)
		{
			Msg("! WARNING: CL: actor [%d] tries to place to slot not own item [%d], that has parent [%d]",
			    GetOwner()->object_id(), pIItem->object_id(), real_parent);
			return false;
		}
	}


	//.	Msg("To Slot %s[%d]", *pIItem->object().cName(), pIItem->object().ID());

	if (!strict_placement && !CanPutInSlot(pIItem, slot_id))
	{
#ifdef _DEBUG
		Msg("there is item %s[%d,%x] in slot %d[%d,%x]", 
				ItemFromSlot(pIItem->GetSlot())->object().cName().c_str(), 
				ItemFromSlot(pIItem->GetSlot())->object().ID(), 
				ItemFromSlot(pIItem->GetSlot()), 
				pIItem->GetSlot(), 
				pIItem->object().ID(),
				pIItem);
#endif
		//.		if(m_slots[pIItem->GetSlot()].m_pIItem == pIItem && !bNotActivate )
		//.			Activate(pIItem->GetSlot());

		return false;
	}

	m_slots[slot_id].m_pIItem = pIItem;

	//удалить из рюкзака или пояса
	TIItemContainer::iterator it_ruck = std::find(m_ruck.begin(), m_ruck.end(), pIItem);
	TIItemContainer::iterator it_belt = std::find(m_belt.begin(), m_belt.end(), pIItem);
	if (!IsGameTypeSingle())
	{
		if (it_ruck != m_ruck.end())
		{
			m_ruck.erase(it_ruck);
			R_ASSERT(it_belt == m_belt.end());
		}
		else if (it_belt != m_belt.end())
		{
			m_belt.erase(it_belt);
			R_ASSERT(it_ruck == m_ruck.end());
		}
		else
		{
			u16 real_parent = pIItem->object().H_Parent() ? pIItem->object().H_Parent()->ID() : u16(-1);
			R_ASSERT2(GetOwner()->object_id() == real_parent,
			          make_string("! ERROR: CL: actor [%d] doesn't contain [%d], real parent is [%d]",
				          GetOwner()->object_id(), pIItem->object_id(), real_parent).c_str()
			);
		}
#ifdef MP_LOGGING
		Msg("--- Actor [%d] places to slot item [%d]", GetOwner()->object_id(), pIItem->object_id());
#endif //#ifdef MP_LOGGING
	}
	else
	{
		if (it_ruck != m_ruck.end())
			m_ruck.erase(it_ruck);
		if (it_belt != m_belt.end())
			m_belt.erase(it_belt);
	}

	bool in_slot = InSlot(pIItem);
	if (in_slot && (pIItem->CurrSlot() != slot_id))
	{
		if (GetActiveSlot() == pIItem->CurrSlot())
			Activate(NO_ACTIVE_SLOT);

		m_slots[pIItem->CurrSlot()].m_pIItem = NULL;
	}

	if (((m_iActiveSlot == slot_id) || (m_iActiveSlot == NO_ACTIVE_SLOT) && m_iNextActiveSlot == NO_ACTIVE_SLOT) && (!
		bNotActivate) && !smart_cast<CPda*>(pIItem))
	{
#ifdef DEBUG
		Msg("---To Slot: activating slot [%d], Frame[%d]", slot_id, Device.dwFrame);
#endif // #ifdef DEBUG
		Activate(slot_id);
	}
	SInvItemPlace p = pIItem->m_ItemCurrPlace;
	m_pOwner->OnItemSlot(pIItem, pIItem->m_ItemCurrPlace);
	pIItem->m_ItemCurrPlace.type = eItemPlaceSlot;
	pIItem->m_ItemCurrPlace.slot_id = slot_id;
	pIItem->OnMoveToSlot(p);

	pIItem->object().processing_activate();
	pIItem->m_inventory_list_order = 0;
	SetDropTaskPending(pIItem, pIItem->GetDropManual());
	UpdatePlacementIndex(pIItem);

	return true;
}

bool CInventory::Belt(PIItem pIItem, bool strict_placement)
{
	if (!strict_placement && !CanPutInBelt(pIItem)) return false;

	//вещь была в слоте
	bool in_slot = InSlot(pIItem);
	const bool already_in_belt = std::find(m_belt.begin(), m_belt.end(), pIItem) != m_belt.end();
	if (in_slot)
	{
		if (GetActiveSlot() == pIItem->CurrSlot())
			Activate(NO_ACTIVE_SLOT);

		m_slots[pIItem->CurrSlot()].m_pIItem = NULL;
	}

	m_belt.insert(m_belt.end(), pIItem);
	if (!already_in_belt)
		pIItem->m_inventory_list_order = m_next_drop_order++;

	if (!in_slot)
	{
		TIItemContainer::iterator it = std::find(m_ruck.begin(), m_ruck.end(), pIItem);
		if (m_ruck.end() != it)
			m_ruck.erase(it);
	}

	CalcTotalWeight();
	InvalidateState();

	SInvItemPlace p = pIItem->m_ItemCurrPlace;
	pIItem->m_ItemCurrPlace.type = eItemPlaceBelt;
	m_pOwner->OnItemBelt(pIItem, p);
	pIItem->OnMoveToBelt(p);

	if (in_slot)
		pIItem->object().processing_deactivate();

	pIItem->object().processing_activate();
	SetDropTaskPending(pIItem, pIItem->GetDropManual());
	UpdatePlacementIndex(pIItem);

	return true;
}

bool CInventory::Ruck(PIItem pIItem, bool strict_placement)
{
	if (!strict_placement && !CanPutInRuck(pIItem)) return false;

	if (!IsGameTypeSingle())
	{
		u16 real_parent = pIItem->object().H_Parent() ? pIItem->object().H_Parent()->ID() : u16(-1);
		if (GetOwner()->object_id() != real_parent)
		{
			Msg("! WARNING: CL: actor [%d] tries to place to ruck not own item [%d], that has parent [%d]",
			    GetOwner()->object_id(), pIItem->object_id(), real_parent);
			return false;
		}
	}

	bool in_slot = InSlot(pIItem);
	const bool already_in_ruck = std::find(m_ruck.begin(), m_ruck.end(), pIItem) != m_ruck.end();
	//вещь была в слоте
	if (in_slot)
	{
		if (GetActiveSlot() == pIItem->CurrSlot())
			Activate(NO_ACTIVE_SLOT);

		m_slots[pIItem->CurrSlot()].m_pIItem = NULL;
	}
	else
	{
		//вещь была на поясе или вообще только поднята с земли
		TIItemContainer::iterator it = std::find(m_belt.begin(), m_belt.end(), pIItem);
		if (m_belt.end() != it)
			m_belt.erase(it);

		if (!IsGameTypeSingle())
		{
			u16 item_parent_id = pIItem->object().H_Parent() ? pIItem->object().H_Parent()->ID() : u16(-1);
			u16 inventory_owner_id = GetOwner()->object_id();
			R_ASSERT2(item_parent_id == inventory_owner_id,
			          make_string(
				          "! ERROR: CL: Actor[%d] tries to place to ruck not own item [%d], real item owner is [%d]",
				          inventory_owner_id, pIItem->object_id(), item_parent_id).c_str()
			);
#ifdef MP_LOGGING
			Msg("--- Actor [%d] place to ruck item [%d]", inventory_owner_id, pIItem->object_id());
#endif
		}
	}

	m_ruck.insert(m_ruck.end(), pIItem);
	if (!already_in_ruck)
		pIItem->m_inventory_list_order = m_next_drop_order++;

	CalcTotalWeight();
	InvalidateState();

	m_pOwner->OnItemRuck(pIItem, pIItem->m_ItemCurrPlace);
	SInvItemPlace prev_place = pIItem->m_ItemCurrPlace;
	pIItem->m_ItemCurrPlace.type = eItemPlaceRuck;
	pIItem->OnMoveToRuck(prev_place);

	if (in_slot)
		pIItem->object().processing_deactivate();

	SetDropTaskPending(pIItem, pIItem->GetDropManual());
	UpdatePlacementIndex(pIItem);
	return true;
}

/*
void CInventory::Activate_deffered	(u32 slot, u32 _frame)
{
	 m_iLoadActiveSlot			= slot;
	 m_iLoadActiveSlotFrame		= _frame;
}*/


void CInventory::Activate(u16 slot, bool bForce)
{
	if (!OnServer())
	{
		return;
	}

	PIItem tmp_item = NULL;
	if (slot != NO_ACTIVE_SLOT)
		tmp_item = ItemFromSlot(slot);

	if (tmp_item && IsSlotBlocked(tmp_item) && (!bForce))
	{
		//to restore after unblocking ...
		SetPrevActiveSlot(slot);
		return;
	}

	if (GetActiveSlot() == slot || (GetNextActiveSlot() == slot && !bForce))
	{
		//		if (m_iNextActiveSlot != slot) {
		//			LPCSTR const name = smart_cast<CGameObject const*>(m_pOwner)->cName().c_str();
		//			if ( !xr_strcmp("jup_b43_stalker_assistant_pri6695", name) )
		//				LogStackTrace	("");
		//			Msg				( "[%6d][%s] CInventory::Activate changing next active slot to %d", Device.dwTimeGlobal, name, slot );
		//		}
		m_iNextActiveSlot = slot;
#ifdef DEBUG
		//		Msg("--- There's no need to activate slot [%d], next active slot is [%d]", slot, m_iNextActiveSlot);
#endif
		return;
	}

	R_ASSERT2(slot<=LastSlot(), "wrong slot number");

	if (slot != NO_ACTIVE_SLOT && !m_slots[slot].CanBeActivated())
		return;

#ifdef DEBUG
	//	Msg("--- Activating slot [%d], inventory owner: [%s], Frame[%d]", slot, m_pOwner->Name(), Device.dwFrame);
#endif // #ifdef DEBUG

	//активный слот не выбран
	if (GetActiveSlot() == NO_ACTIVE_SLOT)
	{
		if (tmp_item)
		{
			//			if ( m_iNextActiveSlot != slot) {
			//				LPCSTR const name = smart_cast<CGameObject const*>(m_pOwner)->cName().c_str();
			//				if ( !xr_strcmp("jup_b43_stalker_assistant_pri6695", name) )
			//					LogStackTrace	("");
			//				Msg				( "[%6d][%s] CInventory::Activate changing next active slot2 to %d", Device.dwTimeGlobal, name, slot );
			//			}
			m_iNextActiveSlot = slot;
		}
		else
		{
			if (slot == GRENADE_SLOT) //fake for grenade
			{
				PIItem gr = SameSlot(GRENADE_SLOT, NULL, true);
				if (gr)
					Slot(GRENADE_SLOT, gr);
			}
		}
	}
		//активный слот задействован
	else if (slot == NO_ACTIVE_SLOT || tmp_item)
	{
		PIItem active_item = ActiveItem();
		if (active_item && !bForce)
		{
			CHudItem* tempItem = active_item->cast_hud_item();
			R_ASSERT2(tempItem, active_item->object().cNameSect().c_str());

			if (tempItem)
				tempItem->SendDeactivateItem();
#ifdef DEBUG
			//			Msg("--- Inventory owner [%s]: send deactivate item [%s]", m_pOwner->Name(), active_item->NameItem());
#endif // #ifdef DEBUG
		}
		else //in case where weapon is going to destroy
		{
			if (tmp_item)
				tmp_item->ActivateItem();

			//!			if ( m_iActiveSlot != slot ) {
			//!				LPCSTR const name = smart_cast<CGameObject const*>(m_pOwner)->cName().c_str();
			//				if ( !xr_strcmp("jup_b43_stalker_assistant_pri6695", name) )
			//					LogStackTrace	("");
			//!				Msg				("[%6d][%s] CInventory::Activate changing active slot from %d to %d", Device.dwTimeGlobal, name, m_iActiveSlot, slot );
			//!			}

			m_iActiveSlot = slot;
		}
		//		if ( m_iNextActiveSlot != slot ) {
		//			LPCSTR const name = smart_cast<CGameObject const*>(m_pOwner)->cName().c_str();
		//			if ( !xr_strcmp("jup_b43_stalker_assistant_pri6695", name) && !slot )
		//				LogStackTrace	("");
		//			Msg				( "[%6d][%s] CInventory::Activate changing next active slot3 to %d", Device.dwTimeGlobal, name, slot );
		//		}
		m_iNextActiveSlot = slot;
	}
}


PIItem CInventory::ItemFromSlot(u16 slot) const
{
	if (slot == NO_ACTIVE_SLOT)
		return nullptr;

	return m_slots[slot].m_pIItem;
}

void CInventory::SendActionEvent(u16 cmd, u32 flags)
{
	CActor* pActor = smart_cast<CActor*>(m_pOwner);
	if (!pActor) return;

	NET_Packet P;
	pActor->u_EventGen(P, GE_INV_ACTION, pActor->ID());
	P.w_u16(cmd);
	P.w_u32(flags);
	P.w_s32(pActor->GetZoomRndSeed());
	P.w_s32(pActor->GetShotRndSeed());
	pActor->u_EventSend(P, net_flags(TRUE, TRUE, FALSE, TRUE));
};

bool CInventory::Action(u16 cmd, u32 flags)
{
	CActor* pActor = smart_cast<CActor*>(m_pOwner);

	if (pActor)
	{
		switch (cmd)
		{
		case kWPN_FIRE:
			{
				pActor->SetShotRndSeed();
			}
			break;
		case kWPN_ZOOM:
			{
				pActor->SetZoomRndSeed();
			}
			break;
		};
	};

	if (g_pGameLevel && OnClient() && pActor)
	{
		switch (cmd)
		{
		case kUSE: break;

		case kDROP:
			{
				if ((flags & CMD_STOP) && !IsGameTypeSingle())
				{
					PIItem tmp_item = ActiveItem();
					if (tmp_item)
					{
						tmp_item->DenyTrade();
					}
				}
				SendActionEvent(cmd, flags);
				return true;
			}
			break;

		case kWPN_NEXT:
		case kWPN_RELOAD:
		case kWPN_FIRE:
		case kWPN_FUNC:
		case kWPN_FIREMODE_NEXT:
		case kWPN_FIREMODE_PREV:
		case kWPN_ZOOM:
		case kTORCH:
		case kNIGHT_VISION:
			{
				SendActionEvent(cmd, flags);
			}
			break;
		}
	}


	if (ActiveItem() &&
		ActiveItem()->Action(cmd, flags))
		return true;
	bool b_send_event = false;
	switch (cmd)
	{
	case kWPN_1:
	case kWPN_2:
	case kWPN_3:
	case kWPN_4:
	case kWPN_5:
	case kWPN_6:
	{
		b_send_event = true;
		if (cmd == kWPN_6 && !IsGameTypeSingle()) return false;

		u16 slot = u16(cmd - kWPN_1 + 1);
		if (flags & CMD_START)
		{
			ActiveWeapon(slot);
		}
	}
	break;
	case kARTEFACT:
	{
		b_send_event = true;
		if (flags & CMD_START)
		{
			if (GetActiveSlot() == ARTEFACT_SLOT &&
				ActiveItem() /*&& IsGameTypeSingle()*/)
			{
				Activate(NO_ACTIVE_SLOT);
			}
			else
			{
				Activate(ARTEFACT_SLOT);
			}
		}
	}
	break;
	case kACTIVE_JOBS:
	{
		b_send_event = true;
		if (flags & CMD_START)
		{
			if (!psActorFlags.test(AF_3D_PDA)) return false;

			if (smart_cast<CPda*>(ActiveItem()))
			{
				Activate(NO_ACTIVE_SLOT);
			}
			else
			{
				Activate(PDA_SLOT);
			}
		}
	}
	break;
	}

	if (b_send_event && g_pGameLevel && OnClient() && pActor)
		SendActionEvent(cmd, flags);

	return false;
}

void CInventory::ActiveWeapon(u16 slot)
{
	// weapon is in active slot
	if (GetActiveSlot() == slot && ActiveItem())
	{
		Activate(NO_ACTIVE_SLOT);

		return;
	}
	Activate(slot);
}

void CInventory::Update()
{
	if (OnServer())
	{
		if (m_iActiveSlot != m_iNextActiveSlot)
		{
			CObject* pActor_owner = smart_cast<CObject*>(m_pOwner);
			if (Level().CurrentViewEntity() == pActor_owner)
			{
				if ((m_iNextActiveSlot != NO_ACTIVE_SLOT) &&
					ItemFromSlot(m_iNextActiveSlot) &&
					!g_player_hud->allow_activation(ItemFromSlot(m_iNextActiveSlot)->cast_hud_item())
				)
					return;
			}
			if (ActiveItem())
			{
				CHudItem* hi = ActiveItem()->cast_hud_item();

				if (!hi->IsHidden())
				{
					if (hi->GetState() == CHUDState::eIdle && hi->GetNextState() == CHUDState::eIdle)
						hi->SendDeactivateItem();

					UpdateDropTasks();
					return;
				}
			}

			if (m_change_after_deactivate)
				ActivateNextGrenage();

			if (GetNextActiveSlot() != NO_ACTIVE_SLOT)
			{
				PIItem tmp_next_active = ItemFromSlot(GetNextActiveSlot());
				if (tmp_next_active)
				{
					if (IsSlotBlocked(tmp_next_active))
					{
						Activate(m_iActiveSlot);
						return;
					}
					else
					{
						tmp_next_active->ActivateItem();
					}
				}
			}

			// demonized: add on changed slot callback
			::luabind::functor<void> funct;
			auto prev_obj = ActiveItem() ? ActiveItem()->object().lua_game_object() : NULL;
			auto prev_slot = m_iActiveSlot;
			m_iActiveSlot = GetNextActiveSlot();
			auto obj = ActiveItem() ? ActiveItem()->object().lua_game_object() : NULL;
			if (ai().script_engine().functor("_G.CActor_OnChangedSlot", funct))
			{
				funct(m_iActiveSlot, obj, prev_slot, prev_obj);
			}
		}
		else if ((GetNextActiveSlot() != NO_ACTIVE_SLOT) && ActiveItem() && ActiveItem()->cast_hud_item() && ActiveItem()->cast_hud_item()->IsHidden())
			ActiveItem()->ActivateItem();
	}
	UpdateDropTasks();
}

void CInventory::UpdateDropTasks()
{
	if (m_pending_drop_items.empty())
	{
		if (m_drop_last_frame)
		{
			m_drop_last_frame = false;
			m_pOwner->OnItemDropUpdate();
		}
		return;
	}

	xr_vector<SDropTaskSnapshot> pending;
	pending.reserve(m_pending_drop_items.size());
	for (auto it = m_pending_drop_items.begin(); it != m_pending_drop_items.end(); ++it)
	{
		pending.push_back({it->first, it->second.item, it->second.object_id, it->second.generation});
	}

	for (const SDropTaskSnapshot& request : pending)
	{
		auto current = m_pending_drop_items.find(request.order);
		if (current == m_pending_drop_items.end() || current->second.item != request.item ||
			current->second.generation != request.generation)
			continue;
		if (!g_pGameLevel)
			continue;
		CInventoryItem* current_item = smart_cast<CInventoryItem*>(g_pGameLevel->Objects.net_Find(request.object_id));
		if (current_item != request.item)
		{
			RemovePendingDropTask(request.item);
			continue;
		}
		if (request.item->m_pInventory != this || !request.item->GetDropManual())
		{
			RemovePendingDropTask(request.item);
			continue;
		}

		UpdateDropItem(request.item);
	}

	if (m_drop_last_frame)
	{
		m_drop_last_frame = false;
		m_pOwner->OnItemDropUpdate();
	}
}

void CInventory::RemovePendingDropTask(PIItem item)
{
	if (!item)
		return;

	auto indexed = m_pending_drop_index.find(item);
	if (indexed == m_pending_drop_index.end())
		return;

	m_pending_drop_items.erase(indexed->second);
	m_pending_drop_index.erase(indexed);
}

void CInventory::ForgetDropTaskItem(PIItem item)
{
	if (!item)
		return;

	RemovePendingDropTask(item);
	item->m_inventory_list_order = 0;
}

void CInventory::SetDropTaskPending(PIItem item, bool pending)
{
	if (!item)
		return;

	if (!pending || item->m_pInventory != this || item->CurrPlace() == eItemPlaceUndefined ||
		std::find(m_all.begin(), m_all.end(), item) == m_all.end())
	{
		RemovePendingDropTask(item);
		return;
	}

	SDropTaskOrder order = {};
	bool found_placement = false;
	for (u16 slot = FirstSlot(); slot <= LastSlot(); ++slot)
	{
		if (ItemFromSlot(slot) == item)
		{
			order.placement = 0;
			order.sequence = slot;
			found_placement = true;
			break;
		}
	}

	if (!found_placement && std::find(m_belt.begin(), m_belt.end(), item) != m_belt.end())
	{
		if (item->m_inventory_list_order == 0)
		{
			R_ASSERT2(false, "belt item is missing its inventory order");
			RemovePendingDropTask(item);
			return;
		}
		order.placement = 1;
		order.sequence = item->m_inventory_list_order;
		found_placement = true;
	}

	if (!found_placement && std::find(m_ruck.begin(), m_ruck.end(), item) != m_ruck.end())
	{
		if (item->m_inventory_list_order == 0)
		{
			R_ASSERT2(false, "ruck item is missing its inventory order");
			RemovePendingDropTask(item);
			return;
		}
		order.placement = 2;
		order.sequence = item->m_inventory_list_order;
		found_placement = true;
	}

	if (!found_placement)
	{
		RemovePendingDropTask(item);
		return;
	}

	auto indexed = m_pending_drop_index.find(item);
	if (indexed != m_pending_drop_index.end())
	{
		const SDropTaskOrder& previous = indexed->second;
		if (!(previous < order) && !(order < previous))
			return;
		RemovePendingDropTask(item);
	}

	SDropTaskRequest request = {item, u16(item->object().ID()), ++m_next_drop_generation};
	m_pending_drop_items[order] = request;
	m_pending_drop_index[item] = order;
}

void CInventory::UpdateDropItem(PIItem pIItem)
{
	if (pIItem->GetDropManual())
	{
		pIItem->SetDropManual(FALSE);
		pIItem->DenyTrade();

		if (OnServer())
		{
			NET_Packet P;
			pIItem->object().u_EventGen(P, GE_OWNERSHIP_REJECT, pIItem->object().H_Parent()->ID());
			P.w_u16(u16(pIItem->object().ID()));
			pIItem->object().u_EventSend(P);
		}
	} // dropManual
}

//ищем на поясе гранату такоже типа
PIItem CInventory::Same(const PIItem pIItem, bool bSearchRuck) const
{
	const TIItemContainer& list = bSearchRuck ? m_ruck : m_belt;

	for (TIItemContainer::const_iterator it = list.begin(); list.end() != it; ++it)
	{
		const PIItem l_pIItem = *it;

		if ((l_pIItem != pIItem) &&
			!xr_strcmp(l_pIItem->object().cNameSect(),
			           pIItem->object().cNameSect()))
			return l_pIItem;
	}
	return NULL;
}

//ищем на поясе вещь для слота 

PIItem CInventory::SameSlot(const u16 slot, PIItem pIItem, bool bSearchRuck) const
{
	if (slot == NO_ACTIVE_SLOT) return NULL;

	const TIItemContainer& list = bSearchRuck ? m_ruck : m_belt;

	for (TIItemContainer::const_iterator it = list.begin(); list.end() != it; ++it)
	{
		PIItem _pIItem = *it;
		if (_pIItem != pIItem && _pIItem->BaseSlot() == slot) return _pIItem;
	}

	return NULL;
}

//найти в инвенторе вещь с указанным именем
PIItem CInventory::Get(LPCSTR name, bool bSearchRuck) const
{
	if (!NativeItemIndexesCurrent())
		const_cast<CInventory*>(this)->RebuildNativeItemIndexes();
	const TIItemContainer& list = bSearchRuck ? m_items_by_ruck : m_items_by_belt;

	for (TIItemContainer::const_iterator it = list.begin(); list.end() != it; ++it)
	{
		PIItem pIItem = *it;
		if (!xr_strcmp(pIItem->object().cNameSect(), name) &&
			pIItem->Useful())
			return pIItem;
	}
	return NULL;
}

PIItem CInventory::Get(CLASS_ID cls_id, bool bSearchRuck) const
{
	if (!NativeItemIndexesCurrent())
		const_cast<CInventory*>(this)->RebuildNativeItemIndexes();
	const TIItemContainer& list = bSearchRuck ? m_items_by_ruck : m_items_by_belt;

	for (TIItemContainer::const_iterator it = list.begin(); list.end() != it; ++it)
	{
		PIItem pIItem = *it;
		if (pIItem->object().CLS_ID == cls_id &&
			pIItem->Useful())
			return pIItem;
	}
	return NULL;
}

PIItem CInventory::Get(const u16 id, bool bSearchRuck) const
{
	if (!NativeItemIndexesCurrent())
		const_cast<CInventory*>(this)->RebuildNativeItemIndexes();

	auto by_id = m_items_by_id.find(id);
	if (by_id == m_items_by_id.end())
		return NULL;

	PIItem item = by_id->second;
	if (bSearchRuck && std::find(m_items_by_ruck.begin(), m_items_by_ruck.end(), item) != m_items_by_ruck.end())
		return item;
	if (!bSearchRuck && std::find(m_items_by_belt.begin(), m_items_by_belt.end(), item) != m_items_by_belt.end())
		return item;
	return NULL;
}

//search both (ruck and belt)
PIItem CInventory::GetAny(LPCSTR name) const
{
	PIItem itm = Get(name, false);
	if (!itm)
		itm = Get(name, true);
	return itm;
}

PIItem CInventory::item(CLASS_ID cls_id) const
{
	if (!NativeItemIndexesCurrent())
		const_cast<CInventory*>(this)->RebuildNativeItemIndexes();
	auto cls = m_items_by_class.find(cls_id);
	if (cls != m_items_by_class.end())
		for (PIItem item : cls->second)
			if (item->Useful())
				return item;
	return NULL;
}

float CInventory::TotalWeight() const
{
	VERIFY(m_fTotalWeight>=0.f);
	return m_fTotalWeight;
}


float CInventory::CalcTotalWeight()
{
	if (!m_weight_cache_valid || m_item_weights.size() != m_all.size())
	{
		RebuildWeightCache();
		return m_fTotalWeight;
	}

	for (PIItem item : m_dirty_weight_items)
	{
		auto cached = m_item_weights.find(item);
		const float new_weight = item && item->m_pInventory == this ? item->Weight() : 0.f;
		const float old_weight = cached == m_item_weights.end() ? 0.f : cached->second;
		m_fTotalWeight += new_weight - old_weight;
		if (cached == m_item_weights.end())
			m_item_weights[item] = new_weight;
		else
			cached->second = new_weight;
	}
	m_dirty_weight_items.clear();
	return m_fTotalWeight;
}

void CInventory::RebuildWeightCache()
{
	m_item_weights.clear();
	m_dirty_weight_items.clear();
	m_fTotalWeight = 0.f;
	for (PIItem item : m_all)
	{
		if (!item)
			continue;
		const float weight = item->Weight();
		m_item_weights[item] = weight;
		m_fTotalWeight += weight;
	}
	m_weight_cache_valid = true;
}

void CInventory::NotifyWeightChanged(PIItem item)
{
	if (!item)
		return;
	if (!m_weight_cache_valid)
		return;
	m_dirty_weight_items.insert(item);
}


u32 CInventory::dwfGetSameItemCount(LPCSTR caSection, bool SearchAll)
{
	if (!NativeItemIndexesCurrent())
		const_cast<CInventory*>(this)->RebuildNativeItemIndexes();

	if (SearchAll)
	{
		auto section = m_items_by_section.find(shared_str(caSection));
		return section == m_items_by_section.end() ? 0 : static_cast<u32>(section->second.size());
	}

	u32 count = 0;
	for (PIItem item : m_items_by_ruck)
		if (!xr_strcmp(item->object().cNameSect(), caSection))
			++count;
	return count;
}

u32 CInventory::dwfGetGrenadeCount(LPCSTR caSection, bool SearchAll)
{
	u32 l_dwCount = 0;
	TIItemContainer& l_list = SearchAll ? m_all : m_ruck;
	for (TIItemContainer::iterator l_it = l_list.begin(); l_list.end() != l_it; ++l_it)
	{
		PIItem l_pIItem = *l_it;
		if (l_pIItem->object().CLS_ID == CLSID_GRENADE_F1 || l_pIItem->object().CLS_ID == CLSID_GRENADE_RGD5)
			++l_dwCount;
	}

	return (l_dwCount);
}

bool CInventory::bfCheckForObject(ALife::_OBJECT_ID tObjectID)
{
	if (!NativeItemIndexesCurrent())
		const_cast<CInventory*>(this)->RebuildNativeItemIndexes();
	return m_items_by_id.find(static_cast<u16>(tObjectID)) != m_items_by_id.end();
}

CInventoryItem* CInventory::get_object_by_id(ALife::_OBJECT_ID tObjectID)
{
	if (!NativeItemIndexesCurrent())
		const_cast<CInventory*>(this)->RebuildNativeItemIndexes();
	auto item = m_items_by_id.find(static_cast<u16>(tObjectID));
	return item == m_items_by_id.end() ? NULL : item->second;
}

//скушать предмет 
#include "game_object_space.h"
#include "script_callback_ex.h"
#include "script_game_object.h"

bool CInventory::Eat(PIItem pIItem)
{
	//устанаовить съедобна ли вещь
	CEatableItem* pItemToEat = smart_cast<CEatableItem*>(pIItem);
	if (!pItemToEat) return false;

	CEntityAlive* entity_alive = smart_cast<CEntityAlive*>(m_pOwner);
	if (!entity_alive) return false;

	CInventoryOwner* IO = smart_cast<CInventoryOwner*>(entity_alive);
	if (!IO) return false;

	CInventory* pInventory = pItemToEat->m_pInventory;
	if (!pInventory || pInventory != this) return false;
	if (pInventory != IO->m_inventory) return false;
	if (pItemToEat->object().H_Parent()->ID() != entity_alive->ID()) return false;

	if (!pItemToEat->UseBy(entity_alive))
		return false;

#ifdef MP_LOGGING
	Msg( "--- Actor [%d] use or eat [%d][%s]", entity_alive->ID(), pItemToEat->object().ID(), pItemToEat->object().cNameSect().c_str() );
#endif // MP_LOGGING
	/*
		::luabind::functor<bool>	funct;
		if (ai().script_engine().functor("_G.CInventory__eat", funct))
		{
			if (!funct(smart_cast<CGameObject*>(pItemToEat->object().H_Parent())->lua_game_object(), (smart_cast<CGameObject*>(pIItem))->lua_game_object()))
				return false;
		}
	*/
	if (Actor()->m_inventory == this)
	{
		if (IsGameTypeSingle())
			Actor()->callback(GameObject::eUseObject)((smart_cast<CGameObject*>(pIItem))->lua_game_object());

		if (pItemToEat->IsUsingCondition() && pItemToEat->GetRemainingUses() < 1 && pItemToEat->CanDelete())
			CurrentGameUI()->GetActorMenu().RefreshCurrentItemCell();

		CurrentGameUI()->GetActorMenu().SetCurrentItem(NULL);
	}

	if (pItemToEat->Empty())
	{
		if (!pItemToEat->CanDelete())
			return false;

		pIItem->SetDropManual(TRUE);
	}

	return true;
}

bool CInventory::ClientEat(PIItem pIItem)
{
	CEatableItem* pItemToEat = smart_cast<CEatableItem*>(pIItem);
	if (!pItemToEat) return false;

	CEntityAlive* entity_alive = smart_cast<CEntityAlive*>(m_pOwner);
	if (!entity_alive) return false;

	CInventoryOwner* IO = smart_cast<CInventoryOwner*>(entity_alive);
	if (!IO) return false;

	CInventory* pInventory = pItemToEat->m_pInventory;
	if (!pInventory || pInventory != this) return false;
	if (pInventory != IO->m_inventory) return false;
	if (pItemToEat->object().H_Parent()->ID() != entity_alive->ID()) return false;

	NET_Packet P;
	CGameObject::u_EventGen(P, GEG_PLAYER_ITEM_EAT, pIItem->parent_id());
	P.w_u16(pIItem->object().ID());
	CGameObject::u_EventSend(P);
	return true;
}

bool CInventory::InSlot(const CInventoryItem* pIItem) const
{
	if (pIItem->CurrPlace() != eItemPlaceSlot) return false;

	VERIFY(m_slots[pIItem->CurrSlot()].m_pIItem == pIItem);

	return true;
}

bool CInventory::InBelt(const CInventoryItem* pIItem) const
{
	if (Get(pIItem->object().ID(), false)) return true;
	return false;
}

bool CInventory::InRuck(const CInventoryItem* pIItem) const
{
	if (Get(pIItem->object().ID(), true)) return true;
	return false;
}


bool CInventory::CanPutInSlot(PIItem pIItem, u16 slot_id) const
{
	if (!m_bSlotsUseful) return false;

	if (!GetOwner()->CanPutInSlot(pIItem, slot_id)) return false;


	if (slot_id == HELMET_SLOT)
	{
		CCustomOutfit* pOutfit = m_pOwner->GetOutfit();
		if (pOutfit && !pOutfit->bIsHelmetAvaliable)
			return false;
	}

	if (slot_id == BACKPACK_SLOT)
	{
		CCustomOutfit* pOutfit = m_pOwner->GetOutfit();
		if (pOutfit && !pOutfit->bIsBackpackAvaliable)
			return false;
	}

	if (slot_id != NO_ACTIVE_SLOT &&
		NULL == ItemFromSlot(slot_id))
		return true;

	return false;
}

//проверяет можем ли поместить вещь на пояс,
//при этом реально ничего не меняется
bool CInventory::CanPutInBelt(PIItem pIItem)
{
	if (InBelt(pIItem)) return false;
	if (!m_bBeltUseful) return false;
	if (!pIItem || !pIItem->Belt()) return false;
	if (m_belt.size() >= BeltWidth()) return false;

	// demonized: Commented out freeroom check
	return true;
	//return FreeRoom_inBelt(m_belt, pIItem, BeltWidth(), 1);
}

//проверяет можем ли поместить вещь в рюкзак,
//при этом реально ничего не меняется
bool CInventory::CanPutInRuck(PIItem pIItem) const
{
	if (InRuck(pIItem)) return false;
	return true;
}

u32 CInventory::dwfGetObjectCount()
{
	return (m_all.size());
}

CInventoryItem* CInventory::tpfGetObjectByIndex(int iIndex)
{
	if ((iIndex >= 0) && (iIndex < (int)m_all.size()))
	{
		TIItemContainer& l_list = m_all;
		int i = 0;
		for (TIItemContainer::iterator l_it = l_list.begin(); l_list.end() != l_it; ++l_it, ++i)
			if (i == iIndex)
				return (*l_it);
	}
	else
	{
		ai().script_engine().script_log(ScriptStorage::eLuaMessageTypeError, "invalid inventory index!");
		return (0);
	}
	R_ASSERT(false);
	return (0);
}

CInventoryItem* CInventory::GetItemFromInventory(LPCSTR caItemName)
{
	if (!NativeItemIndexesCurrent())
		const_cast<CInventory*>(this)->RebuildNativeItemIndexes();
	auto section = m_items_by_section.find(shared_str(caItemName));
	if (section == m_items_by_section.end() || section->second.empty())
		return NULL;
	return section->second.front();
}

CInventoryItem* CInventory::GetItemFromInventory(u16 id)
{
	if (!NativeItemIndexesCurrent())
		const_cast<CInventory*>(this)->RebuildNativeItemIndexes();
	auto item = m_items_by_id.find(id);
	return item == m_items_by_id.end() ? NULL : item->second;
}

bool CInventory::CanTakeItem(CInventoryItem* inventory_item) const
{
	VERIFY(inventory_item);
	VERIFY(m_pOwner);

	if (inventory_item->object().getDestroy()) return false;

	if (!inventory_item->CanTake()) return false;

	TIItemContainer::const_iterator it;
	for (it = m_all.begin(); it != m_all.end(); it++)
		if ((*it)->object().ID() == inventory_item->object().ID()) break;
	VERIFY3(it == m_all.end(), "item already exists in inventory", *inventory_item->object().cName());

	CActor* pActor = smart_cast<CActor*>(m_pOwner);
	//актер всегда может взять вещь
	if (!pActor && (TotalWeight() + inventory_item->Weight() > m_pOwner->MaxCarryWeight()))
		return false;

	return true;
}


u32 CInventory::BeltWidth() const
{
	u32 artefact_count = 0;
	CActor* pActor = smart_cast<CActor*>(m_pOwner);
	if (pActor)
	{
		CCustomOutfit* outfit = pActor->GetOutfit();
		if (outfit)
		{
			artefact_count =  outfit->get_artefact_count();
		}
	}
	::luabind::functor<int> funct;
		if (ai().script_engine().functor("actor_menu_inventory.CInventory_BeltWidth", funct))
		{
			artefact_count = funct(artefact_count);
		}
	return artefact_count; //m_iMaxBelt;
}

void CInventory::AddAvailableItems(TIItemContainer& items_container, bool for_trade, bool bOverride) const
{
	for (TIItemContainer::const_iterator it = m_ruck.begin(); m_ruck.end() != it; ++it)
	{
		PIItem pIItem = *it;
		if (!for_trade || pIItem->CanTrade())
		{
			if (bOverride)
			{
				::luabind::functor<bool> funct;
				if (ai().script_engine().functor("actor_menu_inventory.CInventory_ItemAvailableToTrade", funct))
				{
					if (!funct(m_pOwner->cast_game_object()->lua_game_object(),
					           pIItem->cast_game_object()->lua_game_object()))
						continue;
				}
			}
			items_container.push_back(pIItem);
		}
	}

	if (m_bBeltUseful)
	{
		for (TIItemContainer::const_iterator it = m_belt.begin(); m_belt.end() != it; ++it)
		{
			PIItem pIItem = *it;
			if (!for_trade || pIItem->CanTrade())
			{
				if (bOverride)
				{
					::luabind::functor<bool> funct;
					if (ai().script_engine().functor("actor_menu_inventory.CInventory_ItemAvailableToTrade", funct))
					{
						if (!funct(m_pOwner->cast_game_object()->lua_game_object(),
						           pIItem->cast_game_object()->lua_game_object()))
							continue;
					}
				}
				items_container.push_back(pIItem);
			}
		}
	}

	if (m_bSlotsUseful)
	{
		u16 I = FirstSlot();
		u16 E = LastSlot();
		for (; I <= E; ++I)
		{
			PIItem item = ItemFromSlot(I);
			if (item && (!for_trade || item->CanTrade()))
			{
				if (!SlotIsPersistent(I) || item->BaseSlot() == GRENADE_SLOT)
				{
					if (bOverride)
					{
						::luabind::functor<bool> funct;
						if (ai().script_engine().functor("actor_menu_inventory.CInventory_ItemAvailableToTrade", funct))
						{
							if (!funct(m_pOwner->cast_game_object()->lua_game_object(),
							           item->cast_game_object()->lua_game_object()))
								continue;
						}
					}
					items_container.push_back(item);
				}
			}
		}
	}
}

bool CInventory::isBeautifulForActiveSlot(CInventoryItem* pIItem)
{
	if (!IsGameTypeSingle())
		return (true);

	u16 I = FirstSlot();
	u16 E = LastSlot();
	for (; I <= E; ++I)
	{
		PIItem item = ItemFromSlot(I);
		if (item && item->IsNecessaryItem(pIItem))
			return (true);
	}
	return (false);
}

//.#include "WeaponHUD.h"
void CInventory::Items_SetCurrentEntityHud(bool current_entity)
{
	TIItemContainer::iterator it;
	for (it = m_all.begin(); m_all.end() != it; ++it)
	{
		PIItem pIItem = *it;
		CWeapon* pWeapon = smart_cast<CWeapon*>(pIItem);
		if (pWeapon)
		{
			pWeapon->InitAddons();
			pWeapon->UpdateAddonsVisibility();
		}
	}
};

//call this only via Actor()->SetWeaponHideState()
void CInventory::SetSlotsBlocked(u16 mask, bool bBlock)
{
	R_ASSERT(OnServer() || Level().IsDemoPlayStarted());

	for (u16 i = FirstSlot(), ie = LastSlot(); i <= ie; ++i)
	{
		if (mask & (1 << i))
		{
			if (bBlock)
				BlockSlot(i);
			else
				UnblockSlot(i);
		}
	}

	if (bBlock)
	{
		TryDeactivateActiveSlot();
	}
	else
	{
		TryActivatePrevSlot();
	}
}

void CInventory::TryActivatePrevSlot()
{
	u16 ActiveSlot = GetActiveSlot();
	u16 PrevActiveSlot = GetPrevActiveSlot();
	u16 NextActiveSlot = GetNextActiveSlot();
	if ((
			(ActiveSlot == NO_ACTIVE_SLOT) ||
			(NextActiveSlot == NO_ACTIVE_SLOT)
		) &&
		(PrevActiveSlot != NO_ACTIVE_SLOT))
	{
		PIItem prev_active_item = ItemFromSlot(PrevActiveSlot);
		if (prev_active_item &&
			!IsSlotBlocked(prev_active_item) &&
			m_slots[PrevActiveSlot].CanBeActivated())
		{
#ifndef MASTER_GOLD
			Msg("Set slots blocked: activating prev slot [%d], Frame[%d]", PrevActiveSlot, Device.dwFrame);
#endif // #ifndef MASTER_GOLD
			Activate(PrevActiveSlot);
			SetPrevActiveSlot(NO_ACTIVE_SLOT);
		}
	}
}

void CInventory::TryDeactivateActiveSlot()
{
	u16 ActiveSlot = GetActiveSlot();
	u16 NextActiveSlot = GetNextActiveSlot();

	if ((ActiveSlot == NO_ACTIVE_SLOT) && (NextActiveSlot == NO_ACTIVE_SLOT))
		return;

	PIItem active_item = (ActiveSlot != NO_ACTIVE_SLOT) ? ItemFromSlot(ActiveSlot) : NULL;
	PIItem next_active_item = (NextActiveSlot != NO_ACTIVE_SLOT) ? ItemFromSlot(NextActiveSlot) : NULL;

	if (active_item &&
		(IsSlotBlocked(active_item) || !m_slots[ActiveSlot].CanBeActivated())
	)
	{
#ifndef MASTER_GOLD
		Msg("Set slots blocked: activating slot [-1], Frame[%d]", Device.dwFrame);
#endif // #ifndef MASTER_GOLD
		ItemFromSlot(ActiveSlot)->DiscardState();
		Activate(NO_ACTIVE_SLOT);
		SetPrevActiveSlot(ActiveSlot);
	}
	else if (next_active_item &&
		(IsSlotBlocked(next_active_item) || !m_slots[NextActiveSlot].CanBeActivated())
	)
	{
		Activate(NO_ACTIVE_SLOT);
		SetPrevActiveSlot(NextActiveSlot);
	}
}

void CInventory::BlockSlot(u16 slot_id)
{
	//VERIFY(slot_id <= LAST_SLOT);

	++m_blocked_slots[slot_id];

	VERIFY2(m_blocked_slots[slot_id] < 5,
	        make_string("blocked slot [%d] overflow").c_str());
}

void CInventory::UnblockSlot(u16 slot_id)
{
	//VERIFY(slot_id <= LAST_SLOT);
	VERIFY2(m_blocked_slots[slot_id] > 0,
	        make_string("blocked slot [%d] underflow").c_str());

	--m_blocked_slots[slot_id];
}

bool CInventory::IsSlotBlocked(u16 slot_id) const
{
	if (m_blocked_slots.size() <= slot_id)
		return false;

	return m_blocked_slots[slot_id] > 0;
}

bool CInventory::IsSlotBlocked(PIItem const iitem) const
{
	VERIFY(iitem);
	return IsSlotBlocked(iitem->BaseSlot());
}
