#pragma once

#include "Fsr.h"

namespace RayLinkXe
{
bool Available(ID3D12Device*);
bool Initialize(ID3D12Device*, unsigned quality, unsigned displayWidth, unsigned displayHeight,
    unsigned& renderWidth, unsigned& renderHeight);
bool Dispatch(const RayLinkFsr::NativeFrame&);
// The caller drains the scene and temporal queues before releasing the context.
bool Release();
bool Shutdown();
}
