#include "stdafx.h"
#include "coop_map_heading.h"
#include "xrCoop/coop_map_heading_rules.h"
#include "xrServer_Objects_ALife.h"

#include <cstring>

namespace coop::map_heading
{
void set_offline_direction(LPCSTR spot_type, const CSE_ALifeDynamicObject* record, Fvector2& direction)
{
	constexpr char ally_prefix[] = "coop_ally_";
	if (record && spot_type && std::strncmp(spot_type, ally_prefix, sizeof(ally_prefix) - 1) == 0 && !record->m_bOnline)
	{
		const Direction facing = direction_from_yaw(record->o_Angle.y);
		direction.set(facing.x, facing.z);
	}
	else
	{
		direction.set(0.0f, 0.0f);
	}
}
}
