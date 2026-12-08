#include "stdafx.h"
#include "dx10ConstantBuffer.h"

#include "dx10BufferUtils.h"
#include "../xrRender/dxRenderDeviceRender.h"
#ifdef RAYLINK_DX12
#include "../xrRenderDX12/Failure.h"
#include "../xrRenderDX12/Scene/Context.h"
#endif

dx10ConstantBuffer::~dx10ConstantBuffer()
{
	if (Device.m_pRender && DEV)
		DEV->_DeleteConstantBuffer(this);
	//	Flush();
	_RELEASE(m_pBuffer);
#ifndef RAYLINK_DX12
	xr_free(m_pBufferData);
#endif
}

dx10ConstantBuffer::dx10ConstantBuffer(ID3DShaderReflectionConstantBuffer* pTable)
	: m_bChanged(true)
{
	D3D_SHADER_BUFFER_DESC Desc;

	CHK_DX(pTable->GetDesc(&Desc));

	m_strBufferName._set(Desc.Name);
	m_eBufferType = Desc.Type;
	m_uiBufferSize = Desc.Size;

	//	Fill member list with variable descriptions
	m_MembersList.resize(Desc.Variables);
	m_MembersNames.resize(Desc.Variables);
#ifdef RAYLINK_DX12
	m_memberRanges.resize(Desc.Variables);
#endif
	for (u32 i = 0; i < Desc.Variables; ++i)
	{
		ID3DShaderReflectionVariable* pVar;
		ID3DShaderReflectionType* pType;

		D3D_SHADER_VARIABLE_DESC var_desc;

		pVar = pTable->GetVariableByIndex(i);
		VERIFY(pVar);
		pType = pVar->GetType();
		VERIFY(pType);
		pType->GetDesc(&m_MembersList[i]);
		//	Buffers with the same layout can contain totally different members
		CHK_DX(pVar->GetDesc(&var_desc));
#ifdef RAYLINK_DX12
		// The type label belongs to reflection. The variable name is interned below.
		m_MembersList[i].Name = nullptr;
		m_memberRanges[i] = {var_desc.StartOffset, var_desc.Size};
#endif
		m_MembersNames[i] = var_desc.Name;
	}

#ifndef RAYLINK_DX12
	m_uiMembersCRC = crc32(&m_MembersList[0], Desc.Variables * sizeof(m_MembersList[0]));
#endif

#ifdef RAYLINK_DX12
    dx12::Require(HW.pDevice->CreateConstantShadow(Desc.Size, &m_pBuffer), "CreateConstantShadow");
    m_pBufferData = m_pBuffer->ConstantData();
#else
    R_CHK(dx10BufferUtils::CreateConstantBuffer(&m_pBuffer, Desc.Size));
	VERIFY(m_pBuffer);
	m_pBufferData = xr_malloc(Desc.Size);
	VERIFY(m_pBufferData);
#endif
}

bool dx10ConstantBuffer::Similar(dx10ConstantBuffer& _in)
{
#ifdef RAYLINK_DX12
	if (m_uiBufferSize != _in.m_uiBufferSize || m_memberRanges != _in.m_memberRanges)
		return false;
#endif
	if (m_strBufferName._get() != _in.m_strBufferName._get())
		return false;

	if (m_eBufferType != _in.m_eBufferType)
		return false;

#ifndef RAYLINK_DX12
	if (m_uiMembersCRC != _in.m_uiMembersCRC)
		return false;
#endif

	if (m_MembersList.size() != _in.m_MembersList.size())
		return false;

#ifndef RAYLINK_DX12
	if (memcmp(&m_MembersList[0], &_in.m_MembersList[0], m_MembersList.size() * sizeof(m_MembersList[0])))
		return false;
#endif

	VERIFY(m_MembersNames.size() == _in.m_MembersNames.size());

	int iMemberNum = m_MembersNames.size();
	for (int i = 0; i < iMemberNum; ++i)
	{
#ifdef RAYLINK_DX12
		// Compare the layout fields directly. ABI padding and reflection pointers
		// can differ between two compilations of the same shader.
		const auto& a = m_MembersList[i];
		const auto& b = _in.m_MembersList[i];
		if (a.Class != b.Class || a.Type != b.Type || a.Rows != b.Rows || a.Columns != b.Columns ||
			a.Elements != b.Elements || a.Members != b.Members || a.Offset != b.Offset)
			return false;
#endif
		if (m_MembersNames[i].c_str() != _in.m_MembersNames[i].c_str())
			return false;
	}

	return true;
}

void dx10ConstantBuffer::Flush()
{
#ifdef RAYLINK_DX12
    if (m_bChanged) m_pBuffer->ConstantChanged();
    m_bChanged = false;
#else
    if (m_bChanged)
    {
        void    *pData;
#ifdef USE_DX11
        D3D11_MAPPED_SUBRESOURCE    pSubRes;
        CHK_DX(HW.pContext->Map(m_pBuffer, 0, D3D_MAP_WRITE_DISCARD, 0, &pSubRes));
        pData = pSubRes.pData;
#else
        CHK_DX(m_pBuffer->Map(D3D_MAP_WRITE_DISCARD, 0, &pData));
#endif
        VERIFY(pData);
        VERIFY(m_pBufferData);
        CopyMemory(pData, m_pBufferData, m_uiBufferSize);
#ifdef USE_DX11
        HW.pContext->Unmap(m_pBuffer, 0);
#else
        m_pBuffer->Unmap();
#endif
        m_bChanged = false;
    }
#endif
}
