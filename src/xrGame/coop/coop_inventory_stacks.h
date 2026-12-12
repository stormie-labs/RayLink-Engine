#pragma once

namespace coop
{
inline bool AllowsStacking(CUICellItem* cell)
{
    const auto item = static_cast<PIItem>(cell->m_pData);
    if (!item || !item->m_pInventory) return true;
    if (item->m_pInventory->ItemFromSlot(item->BaseSlot()) == item) return false;
    return !pSettings->line_exist(item->m_section_id, "dont_stack") ||
        pSettings->r_bool(item->m_section_id, "dont_stack") != TRUE;
}

inline bool CanStackIncoming(CUICellItem* item)
{
    // PushChild accepts only a single item. Check again after the virtual
    // comparisons in AddSimilar, since they can change the incoming stack.
    return !item->ChildsCount() && AllowsStacking(item);
}

inline bool MatchesStack(CUICellItem* candidate, CUICellItem* incoming)
{
    return candidate != incoming && candidate->EqualTo(incoming) && AllowsStacking(candidate);
}
}
