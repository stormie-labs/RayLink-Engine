#include "stdafx.h"
#include "dx10SamplerStateCache.h"

#include "../dx10StateUtils.h"
#include "dx10StateCache.h" // coop: dx10_state_create_failed
#include "dx10StateRecords.h"

using dx10StateUtils::operator==;

// fps audit tally, one shared counter across every shader-stage sampler apply, read by the overlay
extern int ps_r__svp_stats;
extern u32 svp_stats_sampler_set;

dx10SamplerStateCache SSManager;

dx10SamplerStateCache::dx10SamplerStateCache():
	m_uiMaxAnisotropy(1), m_uiMipLODBias(0.0f)
{
	static const int iMaxRSStates = 10;
	m_StateArray.reserve(iMaxRSStates);
	ResetDeviceState();
}

dx10SamplerStateCache::~dx10SamplerStateCache()
{
	ClearStateArray();
}

dx10SamplerStateCache::SHandle dx10SamplerStateCache::GetState(D3D_SAMPLER_DESC& desc)
{
	SHandle hResult;

	//	MaxAnisitropy is reset by ValidateState if not aplicable
	//	to the filter mode used.
	desc.MaxAnisotropy = m_uiMaxAnisotropy;
	desc.MipLODBias = m_uiMipLODBias;
	dx10StateUtils::ValidateState(desc);

	u32 crc = dx10StateUtils::GetHash(desc);

	hResult = FindState(desc, crc);

	if (hResult == hInvalidHandle)
	{
		// coop: a failed create keeps no record (dx10StateRecords.h); the slot stays unbound and the next shader asks again
		const dx10_state_records::Added added =
			dx10_state_records::add(m_StateArray, crc, [&](IDeviceState** state) { return CreateState(desc, state); });
		if (added.index == dx10_state_records::not_found)
			dx10_state_create_failed("sampler", added.code);
		else
			hResult = static_cast<SHandle>(added.index);
	}

	return hResult;
}

HRESULT dx10SamplerStateCache::CreateState(StateDecs desc, IDeviceState** ppIState)
{
	*ppIState = nullptr;
	return HW.pDevice->CreateSamplerState(&desc, ppIState);
}

dx10SamplerStateCache::SHandle dx10SamplerStateCache::FindState(const StateDecs& desc, u32 StateCRC)
{
	// coop: a record whose state a re-creation lost is passed over (dx10StateRecords.h)
	const size_t index = dx10_state_records::find(m_StateArray, desc, StateCRC,
		[](const StateDecs& a, const StateDecs& b) { return a == b; });
	return index != dx10_state_records::not_found ? static_cast<SHandle>(index) : (SHandle)hInvalidHandle;
}

void dx10SamplerStateCache::ClearStateArray()
{
	for (u32 i = 0; i < m_StateArray.size(); ++i)
	{
		_RELEASE(m_StateArray[i].m_pState);
	}

	m_StateArray.clear_not_free();
}

void dx10SamplerStateCache::PrepareSamplerStates(
	HArray& samplers,
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT],
	SHandle pCurrentState[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT],
	u32& uiMin,
	u32& uiMax
) const
{
	//	It seems that sizeof pSS is 4 wor win32!
	ZeroMemory(pSS, sizeof(pSS[0])*D3D_COMMONSHADER_SAMPLER_SLOT_COUNT);

	for (u32 i = 0; i < samplers.size(); ++i)
	{
		if (samplers[i] != hInvalidHandle)
		{
			VERIFY(samplers[i]<m_StateArray.size());
			pSS[i] = m_StateArray[samplers[i]].m_pState;
		}
	}

	uiMin = 0;
	uiMax = D3D_COMMONSHADER_SAMPLER_SLOT_COUNT - 1;
}

void dx10SamplerStateCache::VSApplySamplers(HArray& samplers)
{
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
	u32 uiMin;
	u32 uiMax;
	PrepareSamplerStates(samplers, pSS, m_aVSSamplers, uiMin, uiMax);
	if (ps_r__svp_stats) ++svp_stats_sampler_set;
	HW.pContext->VSSetSamplers(uiMin, uiMax - uiMin + 1, &pSS[uiMin]);
}

void dx10SamplerStateCache::PSApplySamplers(HArray& samplers)
{
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
	u32 uiMin;
	u32 uiMax;
	PrepareSamplerStates(samplers, pSS, m_aPSSamplers, uiMin, uiMax);
	if (ps_r__svp_stats) ++svp_stats_sampler_set;
	HW.pContext->PSSetSamplers(uiMin, uiMax - uiMin + 1, &pSS[uiMin]);
}

void dx10SamplerStateCache::GSApplySamplers(HArray& samplers)
{
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
	u32 uiMin;
	u32 uiMax;
	PrepareSamplerStates(samplers, pSS, m_aGSSamplers, uiMin, uiMax);
	if (ps_r__svp_stats) ++svp_stats_sampler_set;
	HW.pContext->GSSetSamplers(uiMin, uiMax - uiMin + 1, &pSS[uiMin]);
}

#ifdef USE_DX11
void dx10SamplerStateCache::HSApplySamplers(HArray& samplers)
{
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
	u32 uiMin;
	u32 uiMax;
	PrepareSamplerStates(samplers, pSS, m_aHSSamplers, uiMin, uiMax);
	if (ps_r__svp_stats) ++svp_stats_sampler_set;
	HW.pContext->HSSetSamplers(uiMin, uiMax - uiMin + 1, &pSS[uiMin]);
}

void dx10SamplerStateCache::DSApplySamplers(HArray& samplers)
{
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
	u32 uiMin;
	u32 uiMax;
	PrepareSamplerStates(samplers, pSS, m_aDSSamplers, uiMin, uiMax);
	if (ps_r__svp_stats) ++svp_stats_sampler_set;
	HW.pContext->DSSetSamplers(uiMin, uiMax - uiMin + 1, &pSS[uiMin]);
}

void dx10SamplerStateCache::CSApplySamplers(HArray& samplers)
{
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
	u32 uiMin;
	u32 uiMax;
	PrepareSamplerStates(samplers, pSS, m_aCSSamplers, uiMin, uiMax);
	if (ps_r__svp_stats) ++svp_stats_sampler_set;
	HW.pContext->CSSetSamplers(uiMin, uiMax - uiMin + 1, &pSS[uiMin]);
}
#endif


void dx10SamplerStateCache::SetMaxAnisotropy(u32 uiMaxAniso)
{
	clamp(uiMaxAniso, (u32)1, (u32)16);

	if (m_uiMaxAnisotropy == uiMaxAniso)
		return;

	m_uiMaxAnisotropy = uiMaxAniso;

	for (u32 i = 0; i < m_StateArray.size(); ++i)
	{
		StateRecord& rec = m_StateArray[i];
		StateDecs desc;

		if (!rec.m_pState)
			continue;

		rec.m_pState->GetDesc(&desc);

		//	MaxAnisitropy is reset by ValidateState if not aplicable
		//	to the filter mode used.
		//	Reason: all checks for aniso applicability are done
		//	in ValidateState.
		desc.MaxAnisotropy = m_uiMaxAnisotropy;
		dx10StateUtils::ValidateState(desc);

		//	This can cause fragmentation if called too often
		rec.m_pState->Release();
		const HRESULT code = CreateState(desc, &rec.m_pState); // coop: a failure leaves the record without a state
		if (FAILED(code) || !rec.m_pState)
			dx10_state_create_failed("sampler", code);
	}
}

void dx10SamplerStateCache::SetMipLODBias(float uiMipLODBias)
{
    if (m_uiMipLODBias == uiMipLODBias)
        return;

    m_uiMipLODBias = uiMipLODBias;

    for (u32 i = 0; i < m_StateArray.size(); ++i)
    {
        StateRecord& rec = m_StateArray[i];
        StateDecs desc;

        if (!rec.m_pState) // coop: its create failed (as in SetMaxAnisotropy)
            continue;

        rec.m_pState->GetDesc(&desc);

        desc.MipLODBias = m_uiMipLODBias;
        dx10StateUtils::ValidateState(desc);

        // This can cause fragmentation if called too often
        rec.m_pState->Release();
        const HRESULT code = CreateState(desc, &rec.m_pState); // coop: a failure leaves the record without a state
        if (FAILED(code) || !rec.m_pState)
            dx10_state_create_failed("sampler", code);
    }
}


void dx10SamplerStateCache::SetMaxAnisotropyAndMipLODBias(u32 uiMaxAniso, float fMipLODBias)
{
	clamp(uiMaxAniso, (u32)1, (u32)16);

	if (m_uiMaxAnisotropy == uiMaxAniso && m_uiMipLODBias == fMipLODBias)
		return;

	m_uiMaxAnisotropy = uiMaxAniso;
	m_uiMipLODBias = fMipLODBias;

	for (u32 i = 0; i < m_StateArray.size(); ++i)
	{
		StateRecord& rec = m_StateArray[i];
		StateDecs desc;

		if (!rec.m_pState)
			continue;

		rec.m_pState->GetDesc(&desc);

		desc.MaxAnisotropy = m_uiMaxAnisotropy;
		desc.MipLODBias = m_uiMipLODBias;
		dx10StateUtils::ValidateState(desc);

		// This can cause fragmentation if called too often
		rec.m_pState->Release();
		CreateState(desc, &rec.m_pState);
	}
}

void dx10SamplerStateCache::ResetDeviceState()
{
	for (int i = 0; i < sizeof(m_aPSSamplers) / sizeof(m_aPSSamplers[0]); ++i)
	{
		m_aPSSamplers[i] = (SHandle)hInvalidHandle;
		m_aVSSamplers[i] = (SHandle)hInvalidHandle;
		m_aGSSamplers[i] = (SHandle)hInvalidHandle;
#ifdef USE_DX11
		m_aHSSamplers[i] = (SHandle)hInvalidHandle;
		m_aDSSamplers[i] = (SHandle)hInvalidHandle;
		m_aCSSamplers[i] = (SHandle)hInvalidHandle;
#endif
	}
}
