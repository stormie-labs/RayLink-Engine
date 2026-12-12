#pragma once

// The render target owns the scene copy and DX12 lighting histories so they share its reset lifetime.
#include "lens_scene.h"
#ifdef RAYLINK_DX12
#include "../../xrRenderDX12/LightingState.h"
#endif
