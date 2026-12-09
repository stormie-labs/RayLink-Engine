#pragma once

namespace raylink
{
inline bool CanUseFastShadowMesh()
{
#ifdef RAYLINK_DX12
    return HW.pContext->CanUsePositionOnlyMesh();
#else
    return true;
#endif
}
}
