#pragma once

// RayLink render commands, registered once from xrRender_initconsole. The temporal effects and frame reports exist only
// in R4; the state reuse switches serve every renderer built on xrRenderDX10 (R3 and R4).
#if RENDER == R_R4
#include "../../RayLinkFsr/Console.h"
#endif
#if (RENDER == R_R3) || (RENDER == R_R4)
#include "state_reuse_console.h"
#endif

namespace coop_render
{
inline void register_console()
{
#if RENDER == R_R4
	RegisterTemporalCommands();
#endif
#if (RENDER == R_R3) || (RENDER == R_R4)
	state_reuse::register_console();
#endif
}
}
