#ifndef	dx10TextureUtils_included
#define	dx10TextureUtils_included
#pragma once

#ifdef RAYLINK_DX12
#include "../xrRenderDX12/Scene/Images.h"
ID3DBaseTexture* LoadMaterialImage(LPCSTR, u32&, std::unique_ptr<dx12::scene::StagedImage>*);
#endif

namespace dx10TextureUtils
{
	DXGI_FORMAT ConvertTextureFormat(D3DFORMAT dx9FMT);
}


#endif	//	dx10TextureUtils_included
