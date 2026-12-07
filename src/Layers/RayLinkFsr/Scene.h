#pragma once

// Included after renderer globals. Shared passes keep their original dimensions on DX11.
namespace RayLinkFsr
{
#ifdef RAYLINK_DX12
unsigned SceneWidth();
unsigned SceneHeight();
void Allocate();
void FinishAllocation();
void BeginScene(bool temporal);
void EndScene(bool temporal);
bool Temporal();
bool JitterProjection(Fmatrix& projection);
#else
inline unsigned SceneWidth() { return Device.dwWidth; }
inline unsigned SceneHeight() { return Device.dwHeight; }
inline bool Temporal() { return false; }
#endif
}
