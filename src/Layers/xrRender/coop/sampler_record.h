#pragma once

// What a sampler cache record carries besides its stock hash and state (xrRenderDX10/StateManager/
// dx10SamplerStateCache.h derives its record from this). Kept apart from sampler_reuse.h so the cache header stays light.
#ifdef RAYLINK_DX12
#include "../../RayLinkFsr/GeometrySampler.h"
#endif

namespace sampler_reuse
{
template <class State>
struct RecordExtras
{
	State* m_spare = nullptr; // the state the last anisotropy switch replaced (dx10SamplerVariants.h)
#ifdef RAYLINK_DX12
	RayLinkFsr::GeometrySampler geometry; // the variant follows its base sampler
	RayLinkFsr::GeometrySampler spareGeometry; // the variant of m_spare
#endif
};
}
