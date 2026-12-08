#pragma once
#include <windows.h>
struct ImDrawData;
namespace dx12
{
HRESULT PrepareOverlay();
HRESULT RenderOverlay(ImDrawData*);
HRESULT CloseOverlay();
}
