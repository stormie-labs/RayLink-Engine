#include "stdafx.h"
#include "UIDragDropListEx.h"
#include "UIScrollBar.h"
#include "object_broker.h"
#include "UICellItem.h"
#include "UICellCustomItems.h"
#include "UICursor.h"
#include "../Level.h"
//Alundaio
#include "../Inventory.h"
#include <dinput.h>
#include <typeinfo>
//-Alundaio

CUIDragItem* CUIDragDropListEx::m_drag_item = NULL;

namespace
{
CUIInventoryCellItem* indexable_inventory_cell(CUICellItem* item)
{
	if (!item || (typeid(*item) != typeid(CUIInventoryCellItem) &&
		typeid(*item) != typeid(CUIAmmoCellItem) && typeid(*item) != typeid(CUIWeaponCellItem)))
		return NULL;

	CUIInventoryCellItem* inventory_cell = smart_cast<CUIInventoryCellItem*>(item);
	return inventory_cell && inventory_cell->object() ? inventory_cell : NULL;
}

u32 first_set_bit(u64 bits)
{
	u32 bit = 0;
	while ((bits & u64(1)) == 0)
	{
		bits >>= 1;
		++bit;
	}
	return bit;
}
}

void CUICell::Clear()
{
	m_bMainItem = false;
	if (m_item) m_item->SetOwnerList(NULL);
	m_item = NULL;
}

CUIDragDropListEx::CUIDragDropListEx()
{
	m_flags.zero();
	m_container = xr_new<CUICellContainer>(this);
	m_vScrollBar = xr_new<CUIScrollBar>();
	m_vScrollBar->SetAutoDelete(true);
	m_selected_item = NULL;
	m_bConditionProgBarVisible = false;

	SetCellSize(Ivector2().set(50, 50));
	SetCellsCapacity(Ivector2().set(0, 0));

	AttachChild(m_container);
	AttachChild(m_vScrollBar);

	m_vScrollBar->SetWindowName("scroll_v");
	Register(m_vScrollBar);
	AddCallbackStr("scroll_v", SCROLLBAR_VSCROLL, CUIWndCallback::void_function(this, &CUIDragDropListEx::OnScrollV));
	AddCallbackStr("cell_item", DRAG_DROP_ITEM_DRAG,
	               CUIWndCallback::void_function(this, &CUIDragDropListEx::OnItemStartDragging));
	AddCallbackStr("cell_item", DRAG_DROP_ITEM_DROP,
	               CUIWndCallback::void_function(this, &CUIDragDropListEx::OnItemDrop));
	AddCallbackStr("cell_item", DRAG_DROP_ITEM_SELECTED,
	               CUIWndCallback::void_function(this, &CUIDragDropListEx::OnItemSelected));
	AddCallbackStr("cell_item", DRAG_DROP_ITEM_LBUTTON_CLICK,
	               CUIWndCallback::void_function(this, &CUIDragDropListEx::OnItemLButtonClick));
	AddCallbackStr("cell_item", DRAG_DROP_ITEM_RBUTTON_CLICK,
	               CUIWndCallback::void_function(this, &CUIDragDropListEx::OnItemRButtonClick));
	AddCallbackStr("cell_item", DRAG_DROP_ITEM_DB_CLICK,
	               CUIWndCallback::void_function(this, &CUIDragDropListEx::OnItemDBClick));
	AddCallbackStr("cell_item", DRAG_DROP_ITEM_FOCUSED_UPDATE,
	               CUIWndCallback::void_function(this, &CUIDragDropListEx::OnItemFocusedUpdate));
	AddCallbackStr("cell_item", WINDOW_FOCUS_RECEIVED,
	               CUIWndCallback::void_function(this, &CUIDragDropListEx::OnItemFocusReceived));
	AddCallbackStr("cell_item", WINDOW_FOCUS_LOST,
	               CUIWndCallback::void_function(this, &CUIDragDropListEx::OnItemFocusLost));

	back_color = 0xFFFFFFFF;
}

CUIDragDropListEx::~CUIDragDropListEx()
{
	DestroyDragItem();

	delete_data(m_container);
}

void CUIDragDropListEx::SetAutoGrow(bool b)
{
	m_flags.set(flAutoGrow, b);
}

bool CUIDragDropListEx::IsAutoGrow()
{
	return !!m_flags.test(flAutoGrow);
}

void CUIDragDropListEx::SetGrouping(bool b)
{
	m_flags.set(flGroupSimilar, b);
}

bool CUIDragDropListEx::IsGrouping()
{
	return !!m_flags.test(flGroupSimilar);
}

void CUIDragDropListEx::SetCustomPlacement(bool b)
{
	m_flags.set(flCustomPlacement, b);
}

bool CUIDragDropListEx::GetCustomPlacement()
{
	return !!m_flags.test(flCustomPlacement);
}

void CUIDragDropListEx::SetVerticalPlacement(bool b)
{
	m_flags.set(flVerticalPlacement, b);
}

void CUIDragDropListEx::SetAlwaysShowScroll(bool b)
{
	m_flags.set(flAlwaysShowScroll, b);
}

bool CUIDragDropListEx::GetVerticalPlacement()
{
	return !!m_flags.test(flVerticalPlacement);
}

void CUIDragDropListEx::SetVirtualCells(bool b)
{
	m_flags.set(flVirtualCells, b);
}

bool CUIDragDropListEx::GetVirtualCells()
{
	return !!m_flags.test(flVirtualCells);
}

void CUIDragDropListEx::SendMessage(CUIWindow* pWnd, s16 msg, void* pData)
{
	CUIWndCallback::OnEvent(pWnd, msg, pData);
}

void CUIDragDropListEx::InitDragDropList(Fvector2 pos, Fvector2 size)
{
	inherited::SetWndPos(pos);
	inherited::SetWndSize(size);
	m_vScrollBar->InitScrollBar(Fvector2().set(size.x, 0.0f), size.y, false);
	m_vScrollBar->SetWndPos(Fvector2().set(m_vScrollBar->GetWndPos().x - m_vScrollBar->GetWidth(),
	                                       m_vScrollBar->GetWndPos().y));
}

void CUIDragDropListEx::OnScrollV(CUIWindow* w, void* pData)
{
	m_container->SetWndPos(Fvector2().set(m_container->GetWndPos().x, float(-m_vScrollBar->GetScrollPos())));
}

void CUIDragDropListEx::CreateDragItem(CUICellItem* itm)
{
	R_ASSERT(!m_drag_item);
	m_drag_item = itm->CreateDragItem();

	if (m_drag_item)
	{
		GetParent()->SetCapture(m_drag_item, true);
	}
}

void CUIDragDropListEx::DestroyDragItem()
{
	if (m_selected_item && m_drag_item && m_drag_item->ParentItem() == m_selected_item)
	{
		VERIFY(m_drag_item->IsMouseCapturer());
		GetParent()->SetCapture(m_drag_item, false);

		delete_data(m_drag_item);
	}
}

Fvector2 CUIDragDropListEx::GetDragItemPosition()
{
	return GetUICursor().GetCursorPosition(); //return m_drag_item->GetPosition();
}


void CUIDragDropListEx::OnDragEvent(CUIDragItem* drag_item, bool b_receive)
{
	if (m_f_drag_event)
		m_f_drag_event(drag_item, b_receive);
}

void CUIDragDropListEx::OnItemStartDragging(CUIWindow* w, void* pData)
{
	OnItemSelected(w, pData);
	CUICellItem* itm = smart_cast<CUICellItem*>(w);

	if (itm != m_selected_item) return;

	if (m_f_item_start_drag && m_f_item_start_drag(itm)) return;

	CreateDragItem(itm);
}

void CUIDragDropListEx::OnItemDrop(CUIWindow* w, void* pData)
{
	OnItemSelected(w, pData);
	CUICellItem* itm = smart_cast<CUICellItem*>(w);
	VERIFY(itm->OwnerList() == itm->OwnerList());

	if (m_f_item_drop && m_f_item_drop(itm))
	{
		DestroyDragItem();
		return;
	}

	CUIDragDropListEx* old_owner = itm->OwnerList();
	CUIDragDropListEx* new_owner = m_drag_item->BackList();

	bool b = (old_owner == new_owner) && !GetCustomPlacement();

	if (old_owner && new_owner && !b)
	{
		CUICellItem* i = old_owner->RemoveItem(itm, (old_owner == new_owner));
		while (i->ChildsCount())
		{
			CUICellItem* _chld = i->PopChild(NULL);
			new_owner->SetItem(_chld, old_owner->GetDragItemPosition());
		}
		new_owner->SetItem(i, old_owner->GetDragItemPosition());
	}
	DestroyDragItem();
}

void CUIDragDropListEx::OnItemDBClick(CUIWindow* w, void* pData)
{
	OnItemSelected(w, pData);
	CUICellItem* itm = smart_cast<CUICellItem*>(w);

	if (m_f_item_db_click)
	{
		if (Level().IR_GetKeyState(DIK_LCONTROL))
		{
			u32 size = itm->ChildsCount();
			for (u32 j = 0; j < size; j++)
				m_f_item_db_click(itm);
		}

		if (m_f_item_db_click(itm))
		{
			DestroyDragItem();
			return;
		}
	}

	CUIDragDropListEx* old_owner = itm->OwnerList();
	VERIFY(m_drag_item==NULL);
	VERIFY(old_owner == this);

	if (old_owner && old_owner->GetCustomPlacement())
	{
		CUICellItem* i = old_owner->RemoveItem(itm, true);
		old_owner->SetItem(i);
	}

	DestroyDragItem();
}

void CUIDragDropListEx::OnItemSelected(CUIWindow* w, void* pData)
{
	m_selected_item = smart_cast<CUICellItem*>(w);
	VERIFY(m_selected_item);
	if (m_f_item_selected)
		m_f_item_selected(m_selected_item);
}

void CUIDragDropListEx::OnItemFocusReceived(CUIWindow* w, void* pData)
{
	if (m_f_item_focus_received)
	{
		CUICellItem* itm = smart_cast<CUICellItem*>(w);
		m_f_item_focus_received(itm);
	}
}

void CUIDragDropListEx::OnItemFocusLost(CUIWindow* w, void* pData)
{
	if (m_f_item_focus_lost)
	{
		CUICellItem* itm = smart_cast<CUICellItem*>(w);
		m_f_item_focus_lost(itm);
	}
}

void CUIDragDropListEx::OnItemFocusedUpdate(CUIWindow* w, void* pData)
{
	if (m_f_item_focused_update)
	{
		CUICellItem* itm = smart_cast<CUICellItem*>(w);
		m_f_item_focused_update(itm);
	}
}

void CUIDragDropListEx::OnItemRButtonClick(CUIWindow* w, void* pData)
{
	//*	OnItemSelected						(w, pData); // instead call function "SetCurrentItem(itm)";
	CUICellItem* itm = smart_cast<CUICellItem*>(w);
	if (m_f_item_rbutton_click)
		m_f_item_rbutton_click(itm);
}

void CUIDragDropListEx::OnItemLButtonClick(CUIWindow* w, void* pData)
{
	//*	OnItemSelected						(w, pData); // instead call function "SetCurrentItem(itm)";
	CUICellItem* itm = smart_cast<CUICellItem*>(w);
	if (m_f_item_lbutton_click)
		m_f_item_lbutton_click(itm);
}

void CUIDragDropListEx::GetClientArea(Frect& r)
{
	GetAbsoluteRect(r);
	if (m_vScrollBar->GetVisible() || m_flags.test(flAlwaysShowScroll))
		r.x2 -= m_vScrollBar->GetWidth();
}

void CUIDragDropListEx::ClearAll(bool bDestroy)
{
	DestroyDragItem();
	m_container->ClearAll(bDestroy);
	m_selected_item = NULL;
	m_container->SetWndPos(Fvector2().set(0, 0));
	ResetCellsCapacity();
}

void CUIDragDropListEx::Compact()
{
	xrCriticalSectionGuard guard(m_container->csUi);
	CUIWindow::WINDOW_LIST wl = m_container->GetChildWndList();
	ClearAll(false);

	CUIWindow::WINDOW_LIST_it it = wl.begin();
	CUIWindow::WINDOW_LIST_it it_e = wl.end();
	for (; it != it_e; ++it)
	{
		CUICellItem* itm = smart_cast<CUICellItem*>(*it);
		SetItem(itm);
	}
}

void CUIDragDropListEx::Draw()
{
	inherited::Draw();

	if (0 && bDebug)
	{
		CGameFont* F = UI().Font().pFontDI;
		F->SetAligment(CGameFont::alCenter);
		F->SetHeightI(0.02f);
		F->OutSetI(0.f, -0.5f);
		F->SetColor(0xffffffff);
		Ivector2 pt = m_container->PickCell(GetUICursor().GetCursorPosition());
		F->OutNext("%d-%d", pt.x, pt.y);
	};
}

void CUIDragDropListEx::Update()
{
	inherited::Update();

	if (m_drag_item)
	{
		Frect wndRect;
		GetAbsoluteRect(wndRect);
		Fvector2 cp = GetUICursor().GetCursorPosition();
		if (wndRect.in(cp))
		{
			if (NULL == m_drag_item->BackList())
				m_drag_item->SetBackList(this);
		}
		else if (this == m_drag_item->BackList())
			m_drag_item->SetBackList(NULL);
	}
}

void CUIDragDropListEx::ReinitScroll()
{
	float h1 = m_container->GetWndSize().y;
	float h2 = GetWndSize().y;
	VERIFY(_valid(h1));
	VERIFY(_valid(h2));
	float dh = h1 - h2;
	m_vScrollBar->Show((dh > 0) || m_flags.test(flAlwaysShowScroll));
	m_vScrollBar->Enable((dh > 0) || m_flags.test(flAlwaysShowScroll));

	if (dh < 0)
	{
		//			dh = 0;
		m_vScrollBar->SetRange(0, 0);
	}
	else
	{
		m_vScrollBar->SetRange(0, iFloor(dh));
	}
	m_vScrollBar->SetScrollPos(0);
	m_vScrollBar->SetStepSize(CellSize().y / 3);
	//		m_vScrollBar->SetPageSize	(iFloor(GetWndSize().y/float(CellSize().y)));
	m_vScrollBar->SetPageSize(1/*CellSize().y*/);

	m_container->SetWndPos(Fvector2().set(0, 0));
}

bool CUIDragDropListEx::OnMouseAction(float x, float y, EUIMessages mouse_action)
{
	bool b = inherited::OnMouseAction(x, y, mouse_action);

	if (m_vScrollBar->IsShown())
	{
		switch (mouse_action)
		{
		case WINDOW_MOUSE_WHEEL_DOWN:
			for (u8 i = 0; i < 4; ++i) { m_vScrollBar->TryScrollInc(); }
			return true;
			break;

		case WINDOW_MOUSE_WHEEL_UP:
			for (u8 i = 0; i < 4; ++i) { m_vScrollBar->TryScrollDec(); }
			return true;
			break;
		}
	}
	return b;
}

const Ivector2& CUIDragDropListEx::CellsCapacity()
{
	return m_container->CellsCapacity();
}

void CUIDragDropListEx::SetCellsCapacity(const Ivector2 c)
{
	m_container->SetCellsCapacity(c);
}

const Ivector2& CUIDragDropListEx::CellSize()
{
	return m_container->CellSize();
}

const Ivector2& CUIDragDropListEx::CellsSpacing()
{
	return m_container->CellsSpacing();
}

void CUIDragDropListEx::SetCellSize(const Ivector2 new_sz)
{
	m_container->SetCellSize(new_sz);
}

void CUIDragDropListEx::SetCellsSpacing(const Ivector2& new_sz)
{
	m_container->SetCellsSpacing(new_sz);
}

int CUIDragDropListEx::ScrollPos()
{
	return m_vScrollBar->GetScrollPos();
}

void CUIDragDropListEx::SetItem(CUICellItem* itm) //auto
{
	if (m_container->AddSimilar(itm))
	{
		return;
	}

	Ivector2 dest_cell_pos = m_container->FindFreeCell(itm->GetGridSize());

	SetItem(itm, dest_cell_pos);
}

void CUIDragDropListEx::SetItem(CUICellItem* itm, Fvector2 abs_pos) // start at cursor pos
{
	if (m_container->AddSimilar(itm)) return;

	const Ivector2 dest_cell_pos = m_container->PickCell(abs_pos);

	if (m_container->ValidCell(dest_cell_pos) && m_container->IsRoomFree(dest_cell_pos, itm->GetGridSize()))
		SetItem(itm, dest_cell_pos);
	else
		SetItem(itm);
}

void CUIDragDropListEx::SetItem(CUICellItem* itm, Ivector2 cell_pos) // start at cell
{
	if (m_container->AddSimilar(itm)) return;
	R_ASSERT(m_container->IsRoomFree(cell_pos, itm->GetGridSize()));

	m_container->PlaceItemAtPos(itm, cell_pos);

	itm->SetWindowName("cell_item");
	Register(itm);
	itm->SetOwnerList(this);
}

bool CUIDragDropListEx::CanSetItem(CUICellItem* itm)
{
	if (m_container->HasFreeSpace(itm->GetGridSize()))
		return true;
	Compact();

	return m_container->HasFreeSpace(itm->GetGridSize());
}

CUICellItem* CUIDragDropListEx::RemoveItem(CUICellItem* itm, bool force_root)
{
	CUICellItem* i = m_container->RemoveItem(itm, force_root);
	i->SetOwnerList((CUIDragDropListEx*)NULL);
	return i;
}

u32 CUIDragDropListEx::ItemsCount()
{
	xrCriticalSectionGuard guard(m_container->csUi);
	return m_container->GetChildWndList().size();
}

bool CUIDragDropListEx::IsOwner(CUICellItem* itm)
{
	return m_container->IsChild(itm);
}

CUICellItem* CUIDragDropListEx::GetItemIdx(u32 idx)
{
	R_ASSERT(idx<ItemsCount());
	xrCriticalSectionGuard guard(m_container->csUi);
	WINDOW_LIST_it it = m_container->GetChildWndList().begin();
	std::advance(it, idx);
	return smart_cast<CUICellItem*>(*it);
}

void CUIDragDropListEx::clear_select_armament()
{
	m_container->clear_select_armament();
}

void CUIDragDropListEx::SetCellsVertAlignment(xr_string alignment)
{
	if (strchr(alignment.c_str(), 't'))
	{
		m_virtual_cells_alignment.y = 0;
		return;
	}
	if (strchr(alignment.c_str(), 'b'))
	{
		m_virtual_cells_alignment.y = 2;
		return;
	}
	m_virtual_cells_alignment.y = 1;
}

void CUIDragDropListEx::SetCellsHorizAlignment(xr_string alignment)
{
	if (strchr(alignment.c_str(), 'l'))
	{
		m_virtual_cells_alignment.x = 0;
		return;
	}
	if (strchr(alignment.c_str(), 'r'))
	{
		m_virtual_cells_alignment.x = 2;
		return;
	}
	m_virtual_cells_alignment.x = 1;
}

Ivector2 CUIDragDropListEx::PickCell(const Fvector2& abs_pos)
{
	return m_container->PickCell(abs_pos);
};

CUICell& CUIDragDropListEx::GetCellAt(const Ivector2& pos)
{
	return m_container->GetCellAt(pos);
};
// =================================================================================================

CUICellContainer::CUICellContainer(CUIDragDropListEx* parent)
{
	m_pParentDragDropList = parent;
	m_occupancy_words_per_row = 0;
	m_first_free_cell_index = 0;
	m_occupancy_dirty = true;
	m_occupancy_legacy_access = false;
	hShader->create("hud\\fog_of_war", "ui\\ui_grid");
	//	hShader_selected->create	( "hud\\fog_of_war", "ui_grid_selected" );
	m_cellSpacing.set(0, 0);
}

CUICellContainer::~CUICellContainer()
{
}

bool CUICellContainer::AddSimilar(CUICellItem* itm)
{
	if (!m_pParentDragDropList->IsGrouping()) return false;

	//Alundaio: Don't stack equipped items
	PIItem iitem = (PIItem)itm->m_pData;
	if (iitem && iitem->m_pInventory)
	{
		if (iitem->m_pInventory->ItemFromSlot(iitem->BaseSlot()) == iitem)
			return false;

		if (pSettings->line_exist(iitem->m_section_id, "dont_stack") && pSettings->r_bool(
			iitem->m_section_id, "dont_stack") == TRUE)
			return false;
	}
	//-Alundaio

	CUICellItem* i = FindSimilar(itm);
	if (i == NULL || i == itm || itm->ChildsCount() > 0)
		return false;

	i->PushChild(itm);
	itm->SetOwnerList(m_pParentDragDropList);

	return true;
}

CUICellItem* CUICellContainer::FindSimilar(CUICellItem* itm)
{
	xrCriticalSectionGuard guard(csUi);
	CUIInventoryCellItem* target_cell = indexable_inventory_cell(itm);
	if (target_cell && m_unindexed_roots.empty())
	{
		const auto section = m_cells_by_section.find(target_cell->object()->m_section_id);
		if (section == m_cells_by_section.end())
			return NULL;

		for (CUICellItem* i : section->second)
		{
			if (i == itm)
				continue;
			if (!i->EqualTo(itm))
				continue;

			PIItem iitem = (PIItem)i->m_pData;
			if (iitem && iitem->m_pInventory)
			{
				if (iitem->m_pInventory->ItemFromSlot(iitem->BaseSlot()) == iitem)
					continue;

				if (pSettings->line_exist(iitem->m_section_id, "dont_stack") && pSettings->r_bool(
					iitem->m_section_id, "dont_stack") == TRUE)
					continue;
			}

			return i;
		}
		return NULL;
	}

	for (WINDOW_LIST_it it = m_ChildWndList.begin(); m_ChildWndList.end() != it; ++it)
	{
#ifdef DEBUG
		CUICellItem* i = smart_cast<CUICellItem*>(*it);
#else
		CUICellItem* i = (CUICellItem*)(*it);
#endif
		if (i == itm)
			continue;
		// coop: the cheap section/condition compare first; the ini lookups below ran for every pair of cells,
		// O(n^2) per list fill of a large trader stock.
		if (!i->EqualTo(itm))
			continue;

		//Alundaio: Don't stack equipped items
		PIItem iitem = (PIItem)i->m_pData;
		if (iitem && iitem->m_pInventory)
		{
			if (iitem->m_pInventory->ItemFromSlot(iitem->BaseSlot()) == iitem)
				continue;

			if (pSettings->line_exist(iitem->m_section_id, "dont_stack") && pSettings->r_bool(
				iitem->m_section_id, "dont_stack") == TRUE)
				continue;
		}
		//-Alundaio

		return i;
	}
	return NULL;
}

void CUICellContainer::IndexRoot(CUICellItem* itm)
{
	CUIInventoryCellItem* inventory_cell = indexable_inventory_cell(itm);
	if (inventory_cell)
		m_cells_by_section[inventory_cell->object()->m_section_id].push_back(itm);
	else
		m_unindexed_roots.push_back(itm);
}

void CUICellContainer::UnindexRoot(CUICellItem* itm)
{
	CUIInventoryCellItem* inventory_cell = indexable_inventory_cell(itm);
	if (inventory_cell)
	{
		auto section = m_cells_by_section.find(inventory_cell->object()->m_section_id);
		if (section == m_cells_by_section.end())
		{
			R_ASSERT2(false, "inventory section index is missing a root");
			return;
		}

		cell_candidates::iterator candidate = std::find(section->second.begin(), section->second.end(), itm);
		R_ASSERT2(candidate != section->second.end(), "inventory section index is missing a root");
		if (candidate == section->second.end())
			return;
		section->second.erase(candidate);
		if (section->second.empty())
			m_cells_by_section.erase(section);
		return;
	}

	cell_candidates::iterator candidate = std::find(m_unindexed_roots.begin(), m_unindexed_roots.end(), itm);
	R_ASSERT2(candidate != m_unindexed_roots.end(), "inventory fallback index is missing a root");
	if (candidate != m_unindexed_roots.end())
		m_unindexed_roots.erase(candidate);
}

void CUICellContainer::PlaceItemAtPos(CUICellItem* itm, Ivector2& cell_pos)
{
	Ivector2 cs = itm->GetGridSize();
	if (m_pParentDragDropList->GetVerticalPlacement())
		std::swap(cs.x, cs.y);

	for (int x = 0; x < cs.x; ++x)
	{
		for (int y = 0; y < cs.y; ++y)
		{
			CUICell& C = GetCellAtUnchecked(Ivector2().set(x, y).add(cell_pos));
			C.SetItem(itm, (x == 0 && y == 0));
		}
	}
	UpdateOccupancyRegion(cell_pos, cs, true);
	itm->SetWndSize(Fvector2().set((m_cellSize.x * cs.x), (m_cellSize.y * cs.y)));
	if (!m_pParentDragDropList->GetVirtualCells())
		itm->SetWndPos(Fvector2().set(((m_cellSpacing.x + m_cellSize.x) * cell_pos.x),
			((m_cellSpacing.y + m_cellSize.y) * cell_pos.y)));
	else
	{
		Ivector2 alignment_vec = m_pParentDragDropList->GetVirtualCellsAlignment();
		Fvector2 pos = Fvector2().set(0, 0);
		if (alignment_vec.x == 1)
			pos.x = (m_pParentDragDropList->GetWndSize().x - cs.x * (m_cellSpacing.x + m_cellSize.x)) / 2;
		else if (alignment_vec.x == 2)
			pos.x = m_pParentDragDropList->GetWndSize().x - cs.x * (m_cellSpacing.x + m_cellSize.x);

		if (alignment_vec.y == 1)
			pos.y = (m_pParentDragDropList->GetWndSize().y - cs.y * (m_cellSpacing.y + m_cellSize.y)) / 2;
		else if (alignment_vec.y == 2)
			pos.y = m_pParentDragDropList->GetWndSize().y - cs.y * (m_cellSpacing.y + m_cellSize.y);
		itm->SetWndPos(pos);
	}


	AttachChild(itm);
	IndexRoot(itm);
	itm->OnAfterChild(m_pParentDragDropList);
}

CUICellItem* CUICellContainer::RemoveItem(CUICellItem* itm, bool force_root)
{
	xrCriticalSectionGuard guard(csUi);
	for (WINDOW_LIST_it it = m_ChildWndList.begin(); m_ChildWndList.end() != it; ++it)
	{
		CUICellItem* i = (CUICellItem*)(*it);

		if (i->HasChild(itm))
		{
			CUICellItem* iii = i->PopChild(itm);
			R_ASSERT(0 == iii->ChildsCount());
			return iii;
		}
	}

	if (!force_root && itm->ChildsCount())
	{
		CUICellItem* iii = itm->PopChild(NULL);
		R_ASSERT(0 == iii->ChildsCount());
		return iii;
	}

	Ivector2 pos = GetItemPos(itm);
	Ivector2 cs = itm->GetGridSize();

	if (m_pParentDragDropList->GetVerticalPlacement())
		std::swap(cs.x, cs.y);

	for (int x = 0; x < cs.x; ++x)
		for (int y = 0; y < cs.y; ++y)
		{
			CUICell& C = GetCellAtUnchecked(Ivector2().set(x, y).add(pos));
			C.Clear();
		}

	UpdateOccupancyRegion(pos, cs, false);
	itm->SetOwnerList(NULL);
	UnindexRoot(itm);
	DetachChild(itm);
	return itm;
}

Ivector2 CUICellContainer::FindFreeCell(const Ivector2& _size)
{
	Ivector2 tmp;
	Ivector2 size = _size;
	bool use_occupancy = !m_occupancy_legacy_access;
	if (use_occupancy && m_occupancy_dirty)
		RebuildOccupancyRows();

	if (m_pParentDragDropList->GetVerticalPlacement())
		std::swap(size.x, size.y);

	if (use_occupancy && size.x == 1 && size.y == 1)
	{
		if (m_first_free_cell_index < m_cells.size())
			return Ivector2().set(
				static_cast<int>(m_first_free_cell_index % m_cellsCapacity.x),
				static_cast<int>(m_first_free_cell_index / m_cellsCapacity.x));
	}
	else
	{
		for (tmp.y = 0; tmp.y <= m_cellsCapacity.y - size.y; ++tmp.y)
			for (tmp.x = 0; tmp.x <= m_cellsCapacity.x - size.x; ++tmp.x)
				if (use_occupancy ? IsRoomFreeFromOccupancy(tmp, size) : IsRoomFree(tmp, _size))
					return tmp;
	}

	if (m_pParentDragDropList->IsAutoGrow() && size.x <= m_cellsCapacity.x)
	{
		Grow();
		return FindFreeCell(_size);
	}
	else
	{
		m_pParentDragDropList->Compact();
		use_occupancy = !m_occupancy_legacy_access;
		if (use_occupancy && m_occupancy_dirty)
			RebuildOccupancyRows();
		if (use_occupancy && size.x == 1 && size.y == 1)
		{
			if (m_first_free_cell_index < m_cells.size())
				return Ivector2().set(
					static_cast<int>(m_first_free_cell_index % m_cellsCapacity.x),
					static_cast<int>(m_first_free_cell_index / m_cellsCapacity.x));
		}
		else
		{
			for (tmp.y = 0; tmp.y <= m_cellsCapacity.y - size.y; ++tmp.y)
				for (tmp.x = 0; tmp.x <= m_cellsCapacity.x - size.x; ++tmp.x)
					if (use_occupancy ? IsRoomFreeFromOccupancy(tmp, size) : IsRoomFree(tmp, _size))
						return tmp;
		}

		R_ASSERT2(0, "there are no free room to place item");
	}
	return tmp;
}

bool CUICellContainer::HasFreeSpace(const Ivector2& _size)
{
	Ivector2 tmp;
	Ivector2 size = _size;
	const bool use_occupancy = !m_occupancy_legacy_access;
	if (use_occupancy && m_occupancy_dirty)
		RebuildOccupancyRows();

	if (m_pParentDragDropList->GetVerticalPlacement())
		std::swap(size.x, size.y);

	if (use_occupancy && size.x == 1 && size.y == 1)
		return m_first_free_cell_index < m_cells.size();

	for (tmp.y = 0; tmp.y <= m_cellsCapacity.y - size.y; ++tmp.y)
		for (tmp.x = 0; tmp.x <= m_cellsCapacity.x - size.x; ++tmp.x)
			if (use_occupancy ? IsRoomFreeFromOccupancy(tmp, size) : IsRoomFree(tmp, _size))
				return true;

	return false;
}

bool CUICellContainer::IsRoomFree(const Ivector2& pos, const Ivector2& _size)
{
	Ivector2 tmp;

	Ivector2 size = _size;
	if (m_pParentDragDropList->GetVerticalPlacement())
		std::swap(size.x, size.y);

	for (tmp.x = pos.x; tmp.x < pos.x + size.x; ++tmp.x)
		for (tmp.y = pos.y; tmp.y < pos.y + size.y; ++tmp.y)
		{
			if (!ValidCell(tmp)) return false;

			CUICell& C = GetCellAtUnchecked(tmp);

			if (!C.Empty()) return false;
		}
	return true;
}

void CUICellContainer::RebuildOccupancyRows()
{
	const u32 columns = m_cellsCapacity.x > 0 ? static_cast<u32>(m_cellsCapacity.x) : 0;
	const u32 rows = m_cellsCapacity.y > 0 ? static_cast<u32>(m_cellsCapacity.y) : 0;
	m_occupancy_words_per_row = (columns + 63) / 64;
	const size_t word_count = static_cast<size_t>(m_occupancy_words_per_row) * rows;
	m_occupancy_rows.resize(word_count);
	std::fill(m_occupancy_rows.begin(), m_occupancy_rows.end(), u64(0));

	for (u32 y = 0; y < rows; ++y)
	{
		const size_t cell_row = static_cast<size_t>(y) * columns;
		const size_t word_row = static_cast<size_t>(y) * m_occupancy_words_per_row;
		for (u32 x = 0; x < columns; ++x)
		{
			if (!m_cells[cell_row + x].Empty())
				m_occupancy_rows[word_row + x / 64] |= u64(1) << (x % 64);
		}
	}
	m_occupancy_dirty = false;
	m_first_free_cell_index = FindFirstFreeCellIndex();
}

size_t CUICellContainer::FindFirstFreeCellIndex() const
{
	const u32 columns = m_cellsCapacity.x > 0 ? static_cast<u32>(m_cellsCapacity.x) : 0;
	const u32 rows = m_cellsCapacity.y > 0 ? static_cast<u32>(m_cellsCapacity.y) : 0;
	if (columns == 0)
		return m_cells.size();

	for (u32 y = 0; y < rows; ++y)
	{
		const size_t word_row = static_cast<size_t>(y) * m_occupancy_words_per_row;
		for (u32 word = 0; word < m_occupancy_words_per_row; ++word)
		{
			const u32 remaining_columns = columns - word * 64;
			const u32 valid_bits = remaining_columns < 64 ? remaining_columns : 64;
			const u64 valid_mask = valid_bits == 64 ? ~u64(0) : (u64(1) << valid_bits) - 1;
			const u64 free_bits = ~m_occupancy_rows[word_row + word] & valid_mask;
			if (free_bits != 0)
				return static_cast<size_t>(y) * columns + word * 64 + first_set_bit(free_bits);
		}
	}
	return m_cells.size();
}

bool CUICellContainer::IsCellOccupiedFromOccupancy(size_t cell_index) const
{
	if (cell_index >= m_cells.size() || m_cellsCapacity.x <= 0)
		return false;

	const u32 columns = static_cast<u32>(m_cellsCapacity.x);
	const u32 x = static_cast<u32>(cell_index % columns);
	const u32 y = static_cast<u32>(cell_index / columns);
	const size_t word_index = static_cast<size_t>(y) * m_occupancy_words_per_row + x / 64;
	return (m_occupancy_rows[word_index] & (u64(1) << (x % 64))) != 0;
}

void CUICellContainer::UpdateOccupancyRegion(const Ivector2& pos, const Ivector2& size, bool occupied)
{
	if (m_occupancy_dirty || m_occupancy_legacy_access)
		return;

	for (int x = 0; x < size.x; ++x)
		for (int y = 0; y < size.y; ++y)
		{
			const int cell_x = pos.x + x;
			const int cell_y = pos.y + y;
			const size_t word_index = static_cast<size_t>(cell_y) * m_occupancy_words_per_row + cell_x / 64;
			const u64 mask = u64(1) << (cell_x % 64);
			if (occupied)
				m_occupancy_rows[word_index] |= mask;
			else
				m_occupancy_rows[word_index] &= ~mask;
		}

	const size_t first_cell_index = static_cast<size_t>(pos.y) * m_cellsCapacity.x + pos.x;
	if (occupied)
	{
		if (first_cell_index <= m_first_free_cell_index)
		{
			while (m_first_free_cell_index < m_cells.size() &&
				IsCellOccupiedFromOccupancy(m_first_free_cell_index))
				++m_first_free_cell_index;
		}
	}
	else if (first_cell_index < m_first_free_cell_index)
		m_first_free_cell_index = first_cell_index;
}

bool CUICellContainer::IsRoomFreeFromOccupancy(const Ivector2& pos, const Ivector2& size) const
{
	if (size.x <= 0 || size.y <= 0)
		return true;
	if (pos.x < 0 || pos.y < 0 || pos.x + size.x > m_cellsCapacity.x || pos.y + size.y > m_cellsCapacity.y)
		return false;

	const int last_x = pos.x + size.x - 1;
	const int first_word = pos.x / 64;
	const int last_word = last_x / 64;
	for (int y = pos.y; y < pos.y + size.y; ++y)
	{
		const size_t word_row = static_cast<size_t>(y) * m_occupancy_words_per_row;
		for (int word = first_word; word <= last_word; ++word)
		{
			const int first_bit = word == first_word ? pos.x % 64 : 0;
			const int last_bit = word == last_word ? last_x % 64 : 63;
			const u64 mask = (~u64(0) << first_bit) & (~u64(0) >> (63 - last_bit));
			if (m_occupancy_rows[word_row + word] & mask)
				return false;
		}
	}
	return true;
}

void CUICellContainer::GetTexUVLT(Fvector2& uv, u32 col, u32 row, u8 select_mode)
{
	switch (select_mode)
	{
	case 0: uv.set(0.00f, 0.0f);
		break;
	case 1: uv.set(0.25f, 0.0f);
		break;
	case 2: uv.set(0.50f, 0.0f);
		break;
	case 3: uv.set(0.75f, 0.0f);
		break;
	default: uv.set(0.00f, 0.0f);
		break;
	}
}


void CUICellContainer::SetCellsCapacity(const Ivector2& c)
{
	m_cellsCapacity = c;
	m_cells.resize(c.x * c.y);
	m_occupancy_dirty = true;
	ReinitSize();
}

void CUICellContainer::SetCellSize(const Ivector2& new_sz)
{
	m_cellSize = new_sz;
	ReinitSize();
}

void CUICellContainer::SetCellsSpacing(const Ivector2& c)
{
	m_cellSpacing = c;
	ReinitSize();
}

Ivector2 CUICellContainer::TopVisibleCell()
{
	return Ivector2().set(0, iFloor(m_pParentDragDropList->ScrollPos() / float(CellSize().y + m_cellSpacing.y)));
}

CUICell& CUICellContainer::GetCellAt(const Ivector2& pos)
{
	m_occupancy_legacy_access = true;
	return GetCellAtUnchecked(pos);
}

CUICell& CUICellContainer::GetCellAtUnchecked(const Ivector2& pos)
{
	R_ASSERT(ValidCell(pos));
	CUICell& c = m_cells[m_cellsCapacity.x * pos.y + pos.x];
	return c;
}

Ivector2 CUICellContainer::GetItemPos(CUICellItem* itm)
{
	for (int x = 0; x < m_cellsCapacity.x; ++x)
		for (int y = 0; y < m_cellsCapacity.y; ++y)
		{
			Ivector2 p;
			p.set(x, y);
			if (GetCellAtUnchecked(p).m_item == itm)
				return p;
		}

	R_ASSERT(0);
	return Ivector2().set(-1, -1);
}

u32 CUICellContainer::GetCellsInRange(const Irect& rect, UI_CELLS_VEC& res)
{
	res.clear_not_free();
	for (int x = rect.x1; x <= rect.x2; ++x)
		for (int y = rect.y1; y <= rect.y2; ++y)
			res.push_back(GetCellAtUnchecked(Ivector2().set(x, y)));

	const UI_CELLS_VEC_IT unique_end = std::unique(res.begin(), res.end());
	res.erase(unique_end, res.end());
	return res.size();
}

void CUICellContainer::ReinitSize()
{
	Ivector2 sz;
	sz.add(CellsSpacing(), CellSize());
	sz.mul(CellsCapacity());
	sz.sub(CellsSpacing());

	SetWndSize(Fvector2().set(sz.x, sz.y));
	m_pParentDragDropList->ReinitScroll();
}

void CUICellContainer::Grow()
{
	SetCellsCapacity(Ivector2().set(m_cellsCapacity.x, m_cellsCapacity.y + 1));
}

void CUICellContainer::Shrink()
{
}

bool CUICellContainer::ValidCell(const Ivector2& pos) const
{
	return !(pos.x < 0 || pos.y < 0 || pos.x >= m_cellsCapacity.x || pos.y >= m_cellsCapacity.y);
}

void CUICellContainer::ClearAll(bool bDestroy)
{
	{
		UI_CELLS_VEC_IT it = m_cells.begin();
		UI_CELLS_VEC_IT it_e = m_cells.end();
		for (; it != it_e; ++it)
			(*it).Clear();
	}
	m_occupancy_dirty = true;

	xrCriticalSectionGuard guard(csUi);
	m_cells_by_section.clear();
	m_unindexed_roots.clear();
	while (!m_ChildWndList.empty())
	{
		CUIWindow* w = m_ChildWndList.back();
		CUICellItem* wc = smart_cast<CUICellItem*>(w);
		VERIFY(!wc->IsAutoDelete());
		DetachChild(wc);

		while (wc->ChildsCount())
		{
			CUICellItem* ci = wc->PopChild(NULL);
			R_ASSERT(ci->ChildsCount()==0);

			if (bDestroy)
				delete_data(ci);
		}

		if (bDestroy)
		{
			delete_data(wc);
		}
	}
}

Ivector2 CUICellContainer::PickCell(const Fvector2& abs_pos)
{
	Ivector2 res;
	Fvector2 ap;
	GetAbsolutePos(ap);
	ap.sub(abs_pos);
	ap.mul(-1);
	res.x = iFloor(ap.x / (m_cellSize.x + m_cellSpacing.x * (m_cellsCapacity.x - 1) / m_cellsCapacity.x));
	res.y = iFloor(ap.y / (m_cellSize.y + m_cellSpacing.y * (m_cellsCapacity.y - 1) / m_cellsCapacity.y));
	if (!ValidCell(res))
		res.set(-1, -1);
	return res;
}


void CUICellContainer::Draw()
{
	Frect clientArea;
	m_pParentDragDropList->GetClientArea(clientArea);

	Ivector2 cell_cnt = m_pParentDragDropList->CellsCapacity();
	if (cell_cnt.x == 0 || cell_cnt.y == 0) return;

	Ivector2 cell_sz = CellSize();
	cell_sz.add(m_cellSpacing);

	Irect tgt_cells;
	tgt_cells.lt = TopVisibleCell();
	tgt_cells.x2 = iFloor((float(clientArea.width()) + float(cell_sz.x) - EPS) / float(cell_sz.x)) + tgt_cells.lt.x;
	tgt_cells.y2 = iFloor((float(clientArea.height()) + float(cell_sz.y) - EPS) / float(cell_sz.y)) + tgt_cells.lt.y;

	clamp(tgt_cells.x2, 0, cell_cnt.x - 1);
	clamp(tgt_cells.y2, 0, cell_cnt.y - 1);

	Fvector2 lt_abs_pos;
	GetAbsolutePos(lt_abs_pos);

	Fvector2 drawLT;
	drawLT.set(lt_abs_pos.x + tgt_cells.lt.x * (cell_sz.x + m_cellSpacing.x),
	           lt_abs_pos.y + tgt_cells.lt.y * (cell_sz.y + m_cellSpacing.y));
	UI().ClientToScreenScaled(drawLT, drawLT.x, drawLT.y);

	const Fvector2 pts[6] = {
		{0.0f, 0.0f}, {1.0f, 0.0f}, {1.0f, 1.0f},
		{0.0f, 0.0f}, {1.0f, 1.0f}, {0.0f, 1.0f}
	};
#define ty 1.0f
#define tx 0.25f
	const Fvector2 uvs[6] = {
		{0.0f, 0.0f}, {tx, 0.0f}, {tx,ty},
		{0.0f, 0.0f}, {tx,ty}, {0.0f,ty}
	};

	// calculate cell size in screen pixels
	Fvector2 f_len, sp_len;
	UI().ClientToScreenScaled(f_len, float(CellSize().x), float(CellSize().y));
	UI().ClientToScreenScaled(sp_len, float(CellsSpacing().x), float(CellsSpacing().y));

	GetCellsInRange(tgt_cells, m_cells_to_draw);

	// fill cell buffer
	u32 max_prim_cnt = ((tgt_cells.width() + 1) * (tgt_cells.height() + 1) * 6);
	UIRender->StartPrimitive(max_prim_cnt, IUIRender::ptTriList, UI().m_currentPointType);

	//	u32 cell_i = 0;
	for (int x = 0; x <= tgt_cells.width(); ++x)
	{
		for (int y = 0; y <= tgt_cells.height(); ++y/*, ++cell_i*/)
		{
			Fvector2 rect_offset;
			rect_offset.set((drawLT.x + f_len.x * x + sp_len.x * x), (drawLT.y + f_len.y * y + sp_len.y * y));

			Ivector2 cpos;
			cpos.set(x, y);
			cpos.add(TopVisibleCell());
			CUICell& ui_cell = GetCellAtUnchecked(cpos);

			u8 select_mode = 0;
			if (!ui_cell.Empty())
			{
				if (ui_cell.m_item->m_cur_mark)
				{
					select_mode = 2;
				}
				else if (ui_cell.m_item->m_selected)
				{
					select_mode = 1;
				}
				else if (ui_cell.m_item->m_select_armament)
				{
					select_mode = 3;
				}
				else if (ui_cell.m_item->m_select_equipped)
				{
					select_mode = 2;
				}
			}

			Fvector2 tp;
			GetTexUVLT(tp, tgt_cells.x1 + x, tgt_cells.y1 + y, select_mode);

			//for (u32 k=0; k<6; ++k,++pv)
			for (u32 k = 0; k < 6; ++k)
			{
				const Fvector2& p = pts[k];
				const Fvector2& uv = uvs[k];
				//pv->set			(iFloor(drawLT.x + p.x*(f_len.x) + f_len.x*x)-0.5f, 
				//				 iFloor(drawLT.y + p.y*(f_len.y) + f_len.y*y)-0.5f, 
				//				 0xFFFFFFFF,tp.x+uv.x,tp.y+uv.y);
				UIRender->PushPoint(iFloor(rect_offset.x + p.x * (f_len.x)) - 0.5f,
				                    iFloor(rect_offset.y + p.y * (f_len.y)) - 0.5f,
				                    0,
				                    m_pParentDragDropList->back_color,
				                    tp.x + uv.x, tp.y + uv.y);
			} //for k
		} //for y
	} // for x
	UI().PushScissor(clientArea);

	UIRender->SetShader(*hShader);
	UIRender->FlushPrimitive();

	//draw shown items in range
	if (m_cells_to_draw.size())
	{
		UI_CELLS_VEC_IT it = m_cells_to_draw.begin();
		for (; it != m_cells_to_draw.end(); ++it) // all cells
		{
			CUICell& cell = (*it);
			if (!cell.Empty() && (cell.m_item->m_drawn_frame != Device.dwFrame))
			{
				cell.m_item->Draw();
			}
		}
	}

	UI().PopScissor();
}

void CUICellContainer::clear_select_armament()
{
	UI_CELLS_VEC_IT itb = m_cells.begin();
	UI_CELLS_VEC_IT ite = m_cells.end();
	for (; itb != ite; ++itb)
	{
		CUICell& cell = (*itb);
		if (cell.m_item)
		{
			cell.m_item->m_select_armament = false;
		}
	}
}
