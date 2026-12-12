#pragma once

namespace coop_render
{
inline void configure_map_renderer()
{
    if (!g_dedicated_server)
        return;

    // A map server has no shader resources for the fluid manager.
    ps_r3_msaa = 0;
    ps_r2_ls_flags.set(R3FLAG_VOLUMETRIC_SMOKE, FALSE);
}
}
