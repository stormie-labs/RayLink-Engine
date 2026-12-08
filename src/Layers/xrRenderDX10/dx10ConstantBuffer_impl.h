#ifndef	dx10ConstantBuffer_impl_included
#define	dx10ConstantBuffer_impl_included
#pragma once

#ifdef RAYLINK_DX12
// coop: Compare the CPU shadow bitwise (including signed zero and NaN payloads).
// Page retirement and binding restoration remain independent of the dirty flag.
IC bool dx10ConstantBuffer::Matches(u32 offset, const void* value, u32 bytes) const
{
	return !m_bChanged && !m_directAccess && offset <= m_uiBufferSize && bytes <= m_uiBufferSize - offset &&
		std::memcmp(static_cast<const BYTE*>(m_pBufferData) + offset, value, bytes) == 0;
}
#endif

IC Fvector4* dx10ConstantBuffer::Access(u16 offset)
{
	m_bChanged = true;

	//	Check buffer size in client code: don't know if actual data will cross
	//	buffer boundaries.
	VERIFY(offset<(int)m_uiBufferSize);
	BYTE* res = ((BYTE*)m_pBufferData) + offset;
	return (Fvector4*)res;
}

IC void dx10ConstantBuffer::set(R_constant* C, R_constant_load& L, const Fmatrix& A)
{
	VERIFY(RC_float == C->type);
	//	TEST
	//return;

	//Fvector4*	it	= c_f.access	(L.index);
	Fvector4* it = Access(L.index);
	switch (L.cls)
	{
	case RC_2x4:
		//c_f.dirty			(L.index,L.index+2);
		VERIFY(u32((u32)L.index+2*lineSize) <= m_uiBufferSize);
		it[0].set(A._11, A._21, A._31, A._41);
		it[1].set(A._12, A._22, A._32, A._42);
		break;
	case RC_3x4:
		//c_f.dirty			(L.index,L.index+3);
		VERIFY(u32((u32)L.index+3*lineSize) <= m_uiBufferSize);
		it[0].set(A._11, A._21, A._31, A._41);
		it[1].set(A._12, A._22, A._32, A._42);
		it[2].set(A._13, A._23, A._33, A._43);
		break;
	case RC_4x4:
		//c_f.dirty			(L.index,L.index+4);
		VERIFY(u32((u32)L.index+4*lineSize) <= m_uiBufferSize);
		it[0].set(A._11, A._21, A._31, A._41);
		it[1].set(A._12, A._22, A._32, A._42);
		it[2].set(A._13, A._23, A._33, A._43);
		it[3].set(A._14, A._24, A._34, A._44);
		break;
	default:
#ifdef DEBUG
		Debug.fatal		(DEBUG_INFO,"Invalid constant run-time-type for '%s'",*C->name);
#else
		NODEFAULT;
#endif
	}
}

IC void dx10ConstantBuffer::set(R_constant* C, R_constant_load& L, const Fvector4& A)
{
	VERIFY(RC_float == C->type);
	VERIFY(RC_1x4 == L.cls || RC_1x3 == L.cls || RC_1x2 == L.cls);
	//Fvector4*	it	= Access(L.index);
	//it->set	(A);

	VERIFY(u32((u32)L.index+lineSize) <= m_uiBufferSize);
	size_t count = 4;
	switch (L.cls)
	{
	case RC_1x2:
		count = 2;
		break;
	case RC_1x3:
		count = 3;
		break;
	case RC_1x4:
		count = 4;
		break;
	default:
		break;
	}

#ifdef RAYLINK_DX12
	if (Matches(L.index, &A[0], u32(count * sizeof(float)))) return;
#endif
	CopyMemory(Access(L.index), &A[0], count*sizeof(float));

	//c_f.access	(L.index)->set	(A);
	//c_f.dirty	(L.index,L.index+1);
}

IC void dx10ConstantBuffer::set(R_constant* C, R_constant_load& L, float A)
{
	VERIFY(RC_float == C->type);
	VERIFY(RC_1x1 == L.cls);
#ifdef RAYLINK_DX12
	if (Matches(L.index, &A, sizeof(A))) return;
#endif
	float* it = (float*)Access(L.index);
	VERIFY(u32((u32)L.index+sizeof(float)) <= m_uiBufferSize);
	*it = A;

	//c_f.access	(L.index)->set	(A);
	//c_f.dirty	(L.index,L.index+1);
}

IC void dx10ConstantBuffer::set(R_constant* C, R_constant_load& L, int A)
{
	VERIFY(RC_int == C->type);
	VERIFY(RC_1x1 == L.cls);
#ifdef RAYLINK_DX12
	if (Matches(L.index, &A, sizeof(A))) return;
#endif
	int* it = (int*)Access(L.index);
	VERIFY(u32((u32)L.index+sizeof(int)) <= m_uiBufferSize);
	*it = A;

	//c_f.access	(L.index)->set	(A);
	//c_f.dirty	(L.index,L.index+1);
}

IC void dx10ConstantBuffer::seta(R_constant* C, R_constant_load& L, u32 e, const Fmatrix& A)
{
	//	TEST
	//return;
	VERIFY(RC_float == C->type);
	u32 base;
	Fvector4* it;
	switch (L.cls)
	{
	case RC_2x4:
		//base				= L.index + 2*e;
		//it					= c_f.access	(base);
		//c_f.dirty			(base,base+2);
		base = (u32)L.index + 2 * lineSize * e;
		it = Access((u16)base);
		VERIFY((base+2*lineSize) <= m_uiBufferSize);
		it[0].set(A._11, A._21, A._31, A._41);
		it[1].set(A._12, A._22, A._32, A._42);
		break;
	case RC_3x4:
		//base				= L.index + 3*e;
		//it					= c_f.access	(base);
		//c_f.dirty			(base,base+3);
		base = (u32)L.index + 3 * lineSize * e;
		it = Access((u16)base);
		VERIFY((base+3*lineSize) <= m_uiBufferSize);
		it[0].set(A._11, A._21, A._31, A._41);
		it[1].set(A._12, A._22, A._32, A._42);
		it[2].set(A._13, A._23, A._33, A._43);
		break;
	case RC_4x4:
		//base				= L.index + 4*e;
		//it					= c_f.access	(base);
		//c_f.dirty			(base,base+4);
		base = (u32)L.index + 4 * lineSize * e;
		it = Access((u16)base);
		VERIFY((base+4*lineSize) <= m_uiBufferSize);
		it[0].set(A._11, A._21, A._31, A._41);
		it[1].set(A._12, A._22, A._32, A._42);
		it[2].set(A._13, A._23, A._33, A._43);
		it[3].set(A._14, A._24, A._34, A._44);
		break;
	default:
#ifdef DEBUG
		Debug.fatal		(DEBUG_INFO,"Invalid constant run-time-type for '%s'",*C->name);
#else
		NODEFAULT;
#endif
	}
}

IC void dx10ConstantBuffer::seta(R_constant* C, R_constant_load& L, u32 e, const Fvector4& A)
{
	//	TEST
	//return;
	VERIFY(RC_float == C->type);
	VERIFY(RC_1x4 == L.cls || RC_1x3 == L.cls || RC_1x2 == L.cls);

	static const u16 lineSize = 4 * sizeof(float);
	u32 base = (u32)L.index + lineSize * e;
#ifdef RAYLINK_DX12
	if (Matches(base, &A[0], lineSize)) return;
#endif
	Fvector4* it = Access((u16)base);
	VERIFY((base+lineSize) <= m_uiBufferSize);
	it->set(A);

	//u32			base	= L.index + e;
	//c_f.access	(base)->set	(A);
	//c_f.dirty	(base,base+1);
}

#ifdef RAYLINK_DX12
IC u32 dx10ConstantBuffer::MemberSize(u16 offset) const
{
	if (offset >= m_uiBufferSize)
		return 0;
	for (const auto& member : m_memberRanges)
		if (member.first == offset)
			return member.second <= m_uiBufferSize - offset ? member.second : 0;
	return 0;
}

IC void dx10ConstantBuffer::SetVectorBanks(const R_constant_load& load, u32 stride, u32 count,
	const Fvector4* first, const Fvector4* second)
{
	if (!first || !second || !count || count > stride)
		return;
	const u32 capacity = MemberSize(load.index) / sizeof(Fvector4);
	if (stride > capacity || count > capacity - stride)
		return;

	const u32 bytes = count * sizeof(Fvector4);
	const u32 next = load.index + stride * sizeof(Fvector4);
	if (Matches(load.index, first, bytes) && Matches(next, second, bytes))
		return;

	// Only the active prefix of each bank belongs to this update.
	auto* data = static_cast<BYTE*>(m_pBufferData);
	std::memcpy(data + load.index, first, bytes);
	std::memcpy(data + next, second, bytes);
	m_bChanged = true;
}
#endif

IC void* dx10ConstantBuffer::AccessDirect(R_constant_load& L, u32 DataSize)
{
#ifdef RAYLINK_DX12
	if (!DataSize || DataSize > MemberSize(L.index))
		return nullptr;
	m_directAccess = true;
	m_bChanged = true;
	return static_cast<BYTE*>(m_pBufferData) + L.index;
#else
	//	Check buffer size in client code: don't know if actual data will cross
	//	buffer boundaries.
	VERIFY(L.index<(int)m_uiBufferSize);
	BYTE* res = ((BYTE*)m_pBufferData) + L.index;

	if ((u32)L.index + DataSize <= m_uiBufferSize)
	{
		m_bChanged = true;
		return res;
	}
	else return 0;
#endif
}

#endif	//	dx10ConstantBuffer_impl_included
