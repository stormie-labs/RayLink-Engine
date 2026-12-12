#pragma once

// The sampler cache's anisotropy switch through the records' spare states (dx10SamplerVariants.h, where the logic and
// its tests live). Included by xrRenderDX10/StateManager/dx10SamplerStateCache.cpp only, after stdafx.
#include "../../xrRenderDX10/StateManager/dx10SamplerVariants.h"
#include "../../xrRenderDX10/StateManager/dx10StateCache.h"
#include "../../xrRenderDX10/dx10StateUtils.h"
#include "sampler_record.h"
#include "state_reuse.h"

namespace sampler_reuse
{
// Brings the record's state to the description creating it at this anisotropy gives, reusing an equal state, and
// answers true. With r__reuse_samplers 0 it drops the DX12 variant and answers false: the cache re-creates the state.
template <class Record>
bool switch_anisotropy(Record& record, u32 anisotropy)
{
	return dx10_sampler_variants::switch_record<D3D_SAMPLER_DESC>(record, state_reuse::samplers != 0,
		[anisotropy](D3D_SAMPLER_DESC& wanted) {
			wanted.MaxAnisotropy = anisotropy;
			dx10StateUtils::ValidateState(wanted);
		},
		[](const D3D_SAMPLER_DESC& wanted, ID3DSamplerState** state) { return HW.pDevice->CreateSamplerState(&wanted, state); },
		[](long code) { dx10_state_create_failed("sampler", code); });
}

using dx10_sampler_variants::forget_variant;
using dx10_sampler_variants::release_extras;
}
