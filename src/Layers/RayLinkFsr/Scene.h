#pragma once

// Included after renderer globals. Shared passes keep their original dimensions on DX11.
#ifdef RAYLINK_DX12
namespace dx12 { class ContactHistory; }
namespace dx12::scene { class ShaderResourceView; class RenderTargetView; }
#endif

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
void BindContactHistory(dx12::ContactHistory& history, unsigned group);
bool JitterProjection(Fmatrix& projection);
// Draws `source`, filtered, over the centre of a `width` by `height` target at `scale` of its size: below 1 it fills the centre,
// above 1 its centre fills the target. Recorded in order with the scene; false when it could not be drawn.
bool StretchCentred(dx12::scene::ShaderResourceView* source, dx12::scene::RenderTargetView* target, unsigned width,
    unsigned height, float scale);
#else
inline unsigned SceneWidth() { return Device.dwWidth; }
inline unsigned SceneHeight() { return Device.dwHeight; }
inline bool Temporal() { return false; }
#endif
}
