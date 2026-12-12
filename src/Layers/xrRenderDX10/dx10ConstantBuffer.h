#ifndef	dx10ConstantBuffer_included
#define	dx10ConstantBuffer_included
#pragma once

struct R_constant;
struct R_constant_load;

class dx10ConstantBuffer : public xr_resource_named
{
public:
	dx10ConstantBuffer(ID3DShaderReflectionConstantBuffer* pTable);
	~dx10ConstantBuffer();

	bool Similar(dx10ConstantBuffer& _in);
	ID3DBuffer* GetBuffer() { return m_pBuffer; }

	void Flush();

	//	Set copy data into constant buffer
	//	Plain buffer member
	void set(R_constant* C, R_constant_load& L, const Fmatrix& A);
	void set(R_constant* C, R_constant_load& L, const Fvector4& A);
	void set(R_constant* C, R_constant_load& L, float A);
	void set(R_constant* C, R_constant_load& L, int A);
	//	Array buffer member
	void seta(R_constant* C, R_constant_load& L, u32 e, const Fmatrix& A);
	void seta(R_constant* C, R_constant_load& L, u32 e, const Fvector4& A);

	void* AccessDirect(R_constant_load& L, u32 DataSize);
#ifdef RAYLINK_DX12
	u32 MemberSize(u16 offset) const;
	void SetVectorBanks(const R_constant_load& load, u32 stride, u32 count,
		const Fvector4* first, const Fvector4* second);
#endif

private:
	Fvector4* Access(u16 offset);
	bool Matches(u32 offset, const void* value, u32 bytes) const; // coop: an equal write keeps the buffer clean
	bool WriteMatrix(u32 offset, u16 cls, u32 element, const Fmatrix& A); // coop: a matrix constant of a clean buffer

private:
	shared_str m_strBufferName;
	D3D_CBUFFER_TYPE m_eBufferType;

	//	Buffer data description
#ifndef RAYLINK_DX12
	u32 m_uiMembersCRC;
#endif
	xr_vector<D3D_SHADER_TYPE_DESC> m_MembersList;
	xr_vector<shared_str> m_MembersNames;

	ID3DBuffer* m_pBuffer;
	u32 m_uiBufferSize; //	Cache buffer size for debug validation
	void* m_pBufferData;
	bool m_bChanged;
	bool m_directAccess = false; // coop: a writable pointer can survive Flush
#ifdef RAYLINK_DX12
	xr_vector<std::pair<u32, u32>> m_memberRanges; // reflected offset and size, in member order
#endif

	static const u32 lineSize = sizeof(Fvector4);

	//	Never try to copy objects of this class due to the pointer and autoptr members
	dx10ConstantBuffer(const dx10ConstantBuffer&);
	dx10ConstantBuffer& operator=(dx10ConstantBuffer&);
};

typedef resptr_core<dx10ConstantBuffer, resptr_base<dx10ConstantBuffer>> ref_cbuffer;

#endif	//	dx10ConstantBuffer_included
