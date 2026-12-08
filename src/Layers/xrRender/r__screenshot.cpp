#include "stdafx.h"
//#include "../../xrEngine/xr_effgamma.h"
#include "xr_effgamma.h"
#include "dxRenderDeviceRender.h"
#include "../xrRender/tga.h"
#include "../../xrEngine/xrImage_Resampler.h"

#ifdef RAYLINK_DX12
#include "../xrRenderDX12/Scene/Encode.h"
#elif defined(USE_DX10) || defined(USE_DX11)
#include "d3dx10tex.h"
#endif	//	USE_DX10

#define	GAMESAVE_SIZE	128

extern u32 ps_r_screenshot_token;

IC u32 convert(float c)
{
	u32 C = iFloor(c);
	if (C > 255) C = 255;
	return C;
}

IC void MouseRayFromPoint(Fvector& direction, int x, int y, Fmatrix& m_CamMat)
{
	int halfwidth = Device.dwWidth / 2;
	int halfheight = Device.dwHeight / 2;

	Ivector2 point2;
	point2.set(x - halfwidth, halfheight - y);

	float size_y = VIEWPORT_NEAR * tanf(deg2rad(60.f) * 0.5f);
	float size_x = size_y / (Device.fHeight_2 / Device.fWidth_2);

	float r_pt = float(point2.x) * size_x / (float)halfwidth;
	float u_pt = float(point2.y) * size_y / (float)halfheight;

	direction.mul(m_CamMat.k, VIEWPORT_NEAR);
	direction.mad(direction, m_CamMat.j, u_pt);
	direction.mad(direction, m_CamMat.i, r_pt);
	direction.normalize();
}

#define SM_FOR_SEND_WIDTH 640
#define SM_FOR_SEND_HEIGHT 480

extern int ps_r4_hdr10_on;

#ifdef RAYLINK_DX12
#include "../xrRenderDX12/Readback.h"
namespace
{
bool CaptureColor(dx12::scene::Resource* source, std::vector<unsigned>& pixels, UINT width = 0, UINT height = 0)
{
    auto* image = static_cast<dx12::scene::Image*>(source);
    const auto d = image->Native()->GetDesc();
    const HRESULT hr = dx12::scene::ReadColor(HW.pContext->Recording(), *image, true,
        ps_r4_hdr10_whitepoint_nits, pixels);
    if (FAILED(hr))
    {
        Msg("! Cannot read screenshot (0x%08X)", unsigned(hr));
        return false;
    }
    if (width && height && (width != d.Width || height != d.Height))
    {
        std::vector<unsigned> resized(size_t(width) * height);
        imf_Process(resized.data(), width, height, pixels.data(), UINT(d.Width), d.Height, imf_lanczos3);
        pixels.swap(resized);
    }
    return true;
}

void WriteCapture(LPCSTR path, CMemoryWriter* memory, const std::vector<unsigned char>& bytes, bool screenshot = false)
{
    if (memory)
    {
        memory->w(bytes.data(), u32(bytes.size()));
        return;
    }
    IWriter* file = screenshot ? FS.w_open("$screenshots$", path) : FS.w_open(path);
    if (!file) { Msg("! Cannot write screenshot %s", path); return; }
    file->w(bytes.data(), u32(bytes.size()));
    FS.w_close(file);
}

void CaptureDds(dx12::scene::Resource* source, UINT width, UINT height, DXGI_FORMAT format, LPCSTR path,
    CMemoryWriter* memory)
{
    std::vector<unsigned> pixels;
    if (!width || !height || !CaptureColor(source, pixels, width, height)) return;
    std::vector<unsigned char> bytes;
    const HRESULT hr = dx12::scene::EncodeDds(pixels.data(), width, height, format, bytes);
    if (FAILED(hr)) { Msg("! Cannot encode DDS screenshot (0x%08X)", unsigned(hr)); return; }
    WriteCapture(path, memory, bytes);
}
}
#endif

#if defined(USE_DX10) || defined(USE_DX11)
void CRender::ScreenshotImpl(ScreenshotMode mode, LPCSTR name, CMemoryWriter* memory_writer)
{
	// demonized: Disable screenshots if HDR is enabled
	if (ps_r4_hdr10_on) {
		return;
	}

	ID3DResource* pSrcTexture;
	HW.pBaseRT->GetResource(&pSrcTexture);

	VERIFY(pSrcTexture);

	// Save
	switch (mode)
	{
#ifdef RAYLINK_DX12
    case IRender_interface::SM_FOR_GAMESAVE:
        CaptureDds(pSrcTexture, GAMESAVE_SIZE, GAMESAVE_SIZE, DXGI_FORMAT_BC1_UNORM, name, nullptr);
        break;
    case IRender_interface::SM_FOR_MPSENDING:
        CaptureDds(pSrcTexture, SM_FOR_SEND_WIDTH, SM_FOR_SEND_HEIGHT, DXGI_FORMAT_BC1_UNORM, name, memory_writer);
        break;
    case IRender_interface::SM_NORMAL:
        {
            std::vector<unsigned> pixels;
            if (!CaptureColor(pSrcTexture, pixels)) break;
            const auto d = pSrcTexture->Native()->GetDesc();
            using dx12::scene::Bitmap;
            const auto format = ps_r_screenshot_token == 0 ? Bitmap::Jpeg :
                (ps_r_screenshot_token == 1 ? Bitmap::Png : Bitmap::Tga);
            std::vector<unsigned char> bytes;
            const HRESULT hr = dx12::scene::EncodeBitmap(pixels.data(), UINT(d.Width), d.Height, format, bytes);
            if (FAILED(hr)) { Msg("! Cannot encode screenshot (0x%08X)", unsigned(hr)); break; }
            string64 stamp;
            string_path path;
            xr_sprintf(path, sizeof(path), "ss_%s_%s_(%s).%s", Core.UserName, timestamp(stamp),
                g_pGameLevel ? g_pGameLevel->name().c_str() : "mainmenu",
                format == Bitmap::Jpeg ? "jpg" : (format == Bitmap::Png ? "png" : "tga"));
            WriteCapture(path, nullptr, bytes, true);
        }
        break;
#else
	case IRender_interface::SM_FOR_GAMESAVE:
		{
			ID3DTexture2D* pSrcSmallTexture;

			D3D_TEXTURE2D_DESC desc;
			ZeroMemory(&desc, sizeof(desc));
			desc.Width = GAMESAVE_SIZE;
			desc.Height = GAMESAVE_SIZE;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_BC1_UNORM;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D_USAGE_DEFAULT;
			desc.BindFlags = D3D10_BIND_SHADER_RESOURCE;
			CHK_DX(HW.pDevice->CreateTexture2D( &desc, NULL, &pSrcSmallTexture ));

			//	D3DX10_TEXTURE_LOAD_INFO *pLoadInfo

#ifdef USE_DX11
			CHK_DX(D3DX11LoadTextureFromTexture(HW.pContext, pSrcTexture,
				NULL, pSrcSmallTexture ));
#else
			CHK_DX(D3DX10LoadTextureFromTexture( pSrcTexture,
				NULL, pSrcSmallTexture ));
#endif

			// save (logical & physical)
			ID3DBlob* saved = 0;
#ifdef USE_DX11
			HRESULT hr = D3DX11SaveTextureToMemory(HW.pContext, pSrcSmallTexture, D3DX11_IFF_DDS, &saved, 0);
#else
			HRESULT hr = D3DX10SaveTextureToMemory(pSrcSmallTexture, D3DX10_IFF_DDS, &saved, 0);
			//HRESULT hr					= D3DXSaveTextureToFileInMemory (&saved,D3DXIFF_DDS,texture,0);
#endif
			if (hr == D3D_OK)
			{
				IWriter* fs = FS.w_open(name);
				if (fs)
				{
					fs->w(saved->GetBufferPointer(), (u32)saved->GetBufferSize());
					FS.w_close(fs);
				}
			}
			_RELEASE(saved);

			// cleanup
			_RELEASE(pSrcSmallTexture);
		}
		break;
	case IRender_interface::SM_FOR_MPSENDING:
		{
			ID3DTexture2D* pSrcSmallTexture;

			D3D_TEXTURE2D_DESC desc;
			ZeroMemory(&desc, sizeof(desc));
			desc.Width = SM_FOR_SEND_WIDTH;
			desc.Height = SM_FOR_SEND_HEIGHT;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_BC1_UNORM;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D_USAGE_DEFAULT;
			desc.BindFlags = D3D_BIND_SHADER_RESOURCE;
			CHK_DX(HW.pDevice->CreateTexture2D( &desc, NULL, &pSrcSmallTexture ));

			//	D3DX10_TEXTURE_LOAD_INFO *pLoadInfo

#ifdef USE_DX11
			CHK_DX(D3DX11LoadTextureFromTexture(HW.pContext, pSrcTexture,
				NULL, pSrcSmallTexture ));
#else
			CHK_DX(D3DX10LoadTextureFromTexture( pSrcTexture,
				NULL, pSrcSmallTexture ));
#endif
			// save (logical & physical)
			ID3DBlob* saved = 0;
#ifdef USE_DX11
			HRESULT hr = D3DX11SaveTextureToMemory(HW.pContext, pSrcSmallTexture, D3DX11_IFF_DDS, &saved, 0);
#else
			HRESULT hr = D3DX10SaveTextureToMemory(pSrcSmallTexture, D3DX10_IFF_DDS, &saved, 0);
			//HRESULT hr					= D3DXSaveTextureToFileInMemory (&saved,D3DXIFF_DDS,texture,0);
#endif
			if (hr == D3D_OK)
			{
				if (!memory_writer)
				{
					IWriter* fs = FS.w_open(name);
					if (fs)
					{
						fs->w(saved->GetBufferPointer(), (u32)saved->GetBufferSize());
						FS.w_close(fs);
					}
				}
				else
				{
					memory_writer->w(saved->GetBufferPointer(), (u32)saved->GetBufferSize());
				}
			}
			_RELEASE(saved);

			// cleanup
			_RELEASE(pSrcSmallTexture);
		}
		break;
	case IRender_interface::SM_NORMAL:
		{
			string64 t_stemp;
			string_path buf;
			xr_sprintf(buf, sizeof(buf), "ss_%s_%s_(%s).%s", Core.UserName, timestamp(t_stemp),
				(g_pGameLevel) ? g_pGameLevel->name().c_str() : "mainmenu", ps_r_screenshot_token == 0 ? "jpg" : (ps_r_screenshot_token == 1 ? "png" : "tga"));
			ID3DBlob* saved = 0;
#ifdef USE_DX11
			CHK_DX(D3DX11SaveTextureToMemory(HW.pContext, pSrcTexture, ps_r_screenshot_token == 0 ? D3DX11_IFF_JPG : (ps_r_screenshot_token == 1 ? D3DX11_IFF_PNG : D3DX11_IFF_BMP), &saved, 0));
#else
			CHK_DX(D3DX10SaveTextureToMemory( pSrcTexture, ps_r_screenshot_token == 0 ? D3DX10_IFF_JPG : (ps_r_screenshot_token == 1 ? D3DX10_IFF_PNG : D3DX10_IFF_BMP), &saved, 0));
#endif
			IWriter* fs = FS.w_open("$screenshots$", buf);
			R_ASSERT(fs);
			fs->w(saved->GetBufferPointer(), (u32)saved->GetBufferSize());
			FS.w_close(fs);
			_RELEASE(saved);
		}
		break;
#endif
	case IRender_interface::SM_FOR_LEVELMAP:
	case IRender_interface::SM_FOR_CUBEMAP:
		{
		string_path buf;
		VERIFY(name);
		strconcat(sizeof(buf), buf, name, ".tga");

		ID3DTexture2D* pTex = Target->t_ss_async;
		HW.pContext->CopyResource(pTex, pSrcTexture);

#ifdef RAYLINK_DX12
		D3D11_TEXTURE2D_DESC capture{};
		xr_vector<unsigned> pixels;
		if (!ReadCapture(pTex, true, capture, pixels)) break;
		u32* data = (u32*)xr_malloc(size_t(capture.Height) * capture.Height * 4);
		imf_Process(data, capture.Height, capture.Height, pixels.data(), capture.Width, capture.Height, imf_lanczos3);
#else
		D3D_MAPPED_TEXTURE2D MappedData;
#ifdef USE_DX11
		HW.pContext->Map(pTex, 0, D3D_MAP_READ, 0, &MappedData);
#else
		pTex->Map(0, D3D_MAP_READ, 0, &MappedData);
#endif
		// Swap r and b, but don't kill alpha
		{
			u32* pPixel = (u32*)MappedData.pData;
			u32* pEnd = pPixel + (Device.dwWidth * Device.dwHeight);

			for (; pPixel != pEnd; pPixel++)
			{
				u32 p = *pPixel;
				*pPixel = color_argb(color_get_A(p), color_get_B(p), color_get_G(p), color_get_R(p));
			}
		}

		u32* data = (u32*)xr_malloc(Device.dwHeight * Device.dwHeight * 4);
		imf_Process(data, Device.dwHeight, Device.dwHeight, (u32*)MappedData.pData, Device.dwWidth, Device.dwHeight, imf_lanczos3);
#ifdef USE_DX11
		HW.pContext->Unmap(pTex, 0);
#else
		pTex->Unmap(0);
#endif
#endif
		IWriter* fs = FS.w_open("$screenshots$", buf);
		R_ASSERT(fs);

		TGAdesc p;
		p.format = IMG_24B;
#ifdef RAYLINK_DX12
		const u32 side = capture.Height;
#else
		const u32 side = Device.dwHeight;
#endif
		p.scanlenght = side * 4;
		p.width = side;
		p.height = side;
		p.data = data;
		p.maketga(*fs);
		xr_free(data);
		FS.w_close(fs);
		}
		break;
	}

	_RELEASE(pSrcTexture);
}

#else	//	USE_DX10

void CRender::ScreenshotImpl(ScreenshotMode mode, LPCSTR name, CMemoryWriter* memory_writer)
{
	if (!Device.b_is_Ready) return;

	// Create temp-surface
	IDirect3DSurface9* pFB;
	D3DLOCKED_RECT D;

	HRESULT hr = HW.pDevice->CreateOffscreenPlainSurface(Device.dwWidth, Device.dwHeight, HW.DevPP.BackBufferFormat,
	                                                     D3DPOOL_SYSTEMMEM, &pFB, nullptr);
	if (FAILED(hr)) return;

	hr = HW.pDevice->GetRenderTargetData(HW.pBaseRT, pFB);
	if (FAILED(hr)) goto _end_;

	hr = pFB->LockRect(&D, 0, D3DLOCK_NOSYSLOCK);
	if (FAILED(hr)) goto _end_;

	// Image processing (gamma-correct)
	u32* pPixel = (u32*)D.pBits;
	u32* pEnd = pPixel + (Device.dwWidth * Device.dwHeight);

	//	Kill alpha
	for (; pPixel != pEnd; pPixel++)
	{
		u32 p = *pPixel;
		*pPixel = color_xrgb(color_get_R(p), color_get_G(p), color_get_B(p));
	}

	hr = pFB->UnlockRect();
	if (hr != D3D_OK) goto _end_;


	// Save
	switch (mode)
	{
	case IRender_interface::SM_FOR_GAMESAVE:
		{
			// texture
			ID3DTexture2D* texture = NULL;
			hr = D3DXCreateTexture(HW.pDevice,GAMESAVE_SIZE,GAMESAVE_SIZE, 1, 0, D3DFMT_DXT1, D3DPOOL_SCRATCH,
			                       &texture);
			if (hr != D3D_OK) goto _end_;
			if (NULL == texture) goto _end_;

			// resize&convert to surface
			IDirect3DSurface9* surface = 0;
			hr = texture->GetSurfaceLevel(0, &surface);
			if (hr != D3D_OK) goto _end_;
			VERIFY(surface);
			hr = D3DXLoadSurfaceFromSurface(surface, 0, 0, pFB, 0, 0,D3DX_DEFAULT, 0);
			_RELEASE(surface);
			if (hr != D3D_OK) goto _end_;

			// save (logical & physical)
			ID3DBlob* saved = 0;
			hr = D3DXSaveTextureToFileInMemory(&saved, D3DXIFF_DDS, texture, 0);
			if (hr != D3D_OK) goto _end_;

			IWriter* fs = FS.w_open(name);
			if (fs)
			{
				fs->w(saved->GetBufferPointer(), saved->GetBufferSize());
				FS.w_close(fs);
			}
			_RELEASE(saved);

			// cleanup
			_RELEASE(texture);
		}
		break;
	case IRender_interface::SM_FOR_MPSENDING:
		{
			// texture
			ID3DTexture2D* texture = NULL;
			hr = D3DXCreateTexture(HW.pDevice,SM_FOR_SEND_WIDTH,SM_FOR_SEND_HEIGHT, 1, 0, D3DFMT_R8G8B8,
			                       D3DPOOL_SCRATCH, &texture);
			if (hr != D3D_OK) goto _end_;
			if (NULL == texture) goto _end_;

			// resize&convert to surface
			IDirect3DSurface9* surface = 0;
			hr = texture->GetSurfaceLevel(0, &surface);
			if (hr != D3D_OK) goto _end_;
			VERIFY(surface);
			hr = D3DXLoadSurfaceFromSurface(surface, 0, 0, pFB, 0, 0,D3DX_DEFAULT, 0);
			_RELEASE(surface);
			if (hr != D3D_OK) goto _end_;

			// save (logical & physical)
			ID3DBlob* saved = 0;
			hr = D3DXSaveTextureToFileInMemory(&saved, D3DXIFF_DDS, texture, 0);
			if (hr != D3D_OK) goto _end_;

			if (!memory_writer)
			{
				IWriter* fs = FS.w_open(name);
				if (fs)
				{
					fs->w(saved->GetBufferPointer(), saved->GetBufferSize());
					FS.w_close(fs);
				}
			}
			else
			{
				memory_writer->w(saved->GetBufferPointer(), saved->GetBufferSize());
			}

			_RELEASE(saved);

			// cleanup
			_RELEASE(texture);
		}
		break;
	case IRender_interface::SM_NORMAL:
		{
			string64 t_stemp;
			string_path buf;
			xr_sprintf(buf, sizeof(buf), "ss_%s_%s_(%s).%s", Core.UserName, timestamp(t_stemp),
			           (g_pGameLevel) ? g_pGameLevel->name().c_str() : "mainmenu", ps_r_screenshot_token == 0 ? "jpg" : (ps_r_screenshot_token == 1 ? "png" : "tga"));
			ID3DBlob* saved = 0;
			CHK_DX(D3DXSaveSurfaceToFileInMemory (&saved, ps_r_screenshot_token == 0 ? D3DXIFF_JPG : (ps_r_screenshot_token == 1 ? D3DXIFF_PNG : D3DXIFF_TGA) ,pFB,0,0));
			IWriter* fs = FS.w_open("$screenshots$", buf);
			R_ASSERT(fs);
			fs->w(saved->GetBufferPointer(), saved->GetBufferSize());
			FS.w_close(fs);
			_RELEASE(saved);
		}
		break;
	case IRender_interface::SM_FOR_LEVELMAP:
	case IRender_interface::SM_FOR_CUBEMAP:
		{
			//				string64			t_stemp;
			string_path buf;
			VERIFY(name);
			strconcat(sizeof(buf), buf, name, ".tga");
			IWriter* fs = FS.w_open("$screenshots$", buf);
			R_ASSERT(fs);
			TGAdesc p;
			p.format = IMG_24B;

			//	TODO: DX10: This is totally incorrect but mimics 
			//	original behavior. Fix later.
			hr = pFB->LockRect(&D, 0,D3DLOCK_NOSYSLOCK);
			if (hr != D3D_OK) return;
			hr = pFB->UnlockRect();
			if (hr != D3D_OK) goto _end_;

			// save
			u32* data = (u32*)xr_malloc(Device.dwHeight * Device.dwHeight * 4);
			imf_Process(data, Device.dwHeight, Device.dwHeight, (u32*)D.pBits, Device.dwWidth, Device.dwHeight,
			            imf_lanczos3);
			p.scanlenght = Device.dwHeight * 4;
			p.width = Device.dwHeight;
			p.height = Device.dwHeight;
			p.data = data;
			p.maketga(*fs);
			xr_free(data);

			FS.w_close(fs);
		}
		break;
	}

_end_:
	_RELEASE(pFB);
}

#endif	//	USE_DX10

void CRender::Screenshot(ScreenshotMode mode, LPCSTR name)
{
	ScreenshotImpl(mode, name, NULL);
}

void CRender::Screenshot(ScreenshotMode mode, CMemoryWriter& memory_writer)
{
	if (mode != SM_FOR_MPSENDING)
	{
		Log("~ Not implemented screenshot mode...");
		return;
	}
	ScreenshotImpl(mode, NULL, &memory_writer);
}

void CRender::ScreenshotAsyncBegin()
{
	VERIFY(!m_bMakeAsyncSS);
	m_bMakeAsyncSS = true;
}

#if defined(USE_DX10) || defined(USE_DX11)

void CRender::ScreenshotAsyncEnd(CMemoryWriter& memory_writer)
{
	VERIFY(!m_bMakeAsyncSS);

	//	Don't own. No need to release.
	ID3DTexture2D* pTex = Target->t_ss_async;

#ifdef RAYLINK_DX12
	D3D11_TEXTURE2D_DESC capture{};
	xr_vector<unsigned> pixels;
	if (!ReadCapture(pTex, false, capture, pixels)) return;
	memory_writer.w(&capture.Width, sizeof(capture.Width));
	memory_writer.w(&capture.Height, sizeof(capture.Height));
	memory_writer.w(pixels.data(), u32(pixels.size() * sizeof(unsigned)));
#else
	D3D_MAPPED_TEXTURE2D MappedData;

#ifdef USE_DX11
	HW.pContext->Map(pTex, 0, D3D_MAP_READ, 0, &MappedData);
#else
	pTex->Map(0, D3D_MAP_READ, 0, &MappedData);
#endif

	{
		u32* pPixel = (u32*)MappedData.pData;
		u32* pEnd = pPixel + (Device.dwWidth * Device.dwHeight);

		//	Kill alpha and swap r and b.
		for (; pPixel != pEnd; pPixel++)
		{
			u32 p = *pPixel;
			*pPixel = color_xrgb(
				color_get_B(p),
				color_get_G(p),
				color_get_R(p)
			);
		}

		memory_writer.w(&Device.dwWidth, sizeof(Device.dwWidth));
		memory_writer.w(&Device.dwHeight, sizeof(Device.dwHeight));
		memory_writer.w(MappedData.pData, (Device.dwWidth * Device.dwHeight) * 4);
	}

#ifdef USE_DX11
	HW.pContext->Unmap(pTex, 0);
#else
	pTex->Unmap(0);
#endif
#endif
}

#else	//	USE_DX10

void CRender::ScreenshotAsyncEnd(CMemoryWriter& memory_writer)
{
	if (!Device.b_is_Ready) return;

	VERIFY(!m_bMakeAsyncSS);

	D3DLOCKED_RECT D;
	HRESULT hr;
	IDirect3DSurface9* pFB;

	pFB = Target->pFB;

	hr = pFB->LockRect(&D, 0,D3DLOCK_NOSYSLOCK);
	if (hr != D3D_OK) return;

#if	RENDER == R_R1
	u32 rtWidth = Target->get_rtwidth();
	u32 rtHeight = Target->get_rtheight();
#else	//	RENDER != R_R1
	u32 rtWidth = Device.dwWidth;
	u32 rtHeight = Device.dwHeight;
#endif	//	RENDER != R_R1

	// Image processing (gamma-correct)
	u32* pPixel = (u32*)D.pBits;
	u32* pOrigin = pPixel;
	u32* pEnd = pPixel + (rtWidth * rtHeight);

	//	Kill alpha
#if	RENDER != R_R1
	if (Target->rt_Color->fmt == D3DFMT_A16B16G16R16F)
	{
		static const int iMaxPixelsInARow = 1024;
		D3DXFLOAT16* pPixelElement16 = (D3DXFLOAT16*)pPixel;

		FLOAT tmpArray[4 * iMaxPixelsInARow];
		while (pPixel != pEnd)
		{
			const int iProcessPixels = _min(iMaxPixelsInARow, (s32)(pEnd - pPixel));

			D3DXFloat16To32Array(tmpArray, pPixelElement16, iProcessPixels * 4);

			for (int i = 0; i < iProcessPixels; ++i)
			{
				*pPixel = color_argb_f(
					1.0f,
					tmpArray[i * 4],
					tmpArray[i * 4 + 1],
					tmpArray[i * 4 + 2]
				);

				++pPixel;
			}

			pPixelElement16 += iProcessPixels * 4;
		}
	}
	else
#endif	//	RENDER != R_R1
	{
		for (; pPixel != pEnd; pPixel++)
		{
			u32 p = *pPixel;
			*pPixel = color_xrgb(
				color_get_R(p),
				color_get_G(p),
				color_get_B(p)
			);
		}
	}

	{
		memory_writer.w(&rtWidth, sizeof(rtWidth));
		memory_writer.w(&rtHeight, sizeof(rtHeight));
		memory_writer.w(pOrigin, (rtWidth * rtHeight) * 4);
	}

	hr = pFB->UnlockRect();
}

#endif	//	USE_DX10

void DoAsyncScreenshot()
{
	RImplementation.Target->DoAsyncScreenshot();
}

// Antglobes: Export Screenshot Func + variable resolution & encoding
#if defined(USE_DX10) || defined(USE_DX11)
void CRender::TakeScreenshot(LPCSTR path, Fvector2 dimensions, DxEncoding encoding)
{
	// demonized: Disable screenshots if HDR is enabled
	if (ps_r4_hdr10_on) {
		return;
	}
	if (!Device.b_is_Ready) return;

	string_path fname;
	if (0 == strext(path)) strconcat(sizeof(fname), fname, path, ".dds");
	else xr_strcpy(fname, sizeof(fname), path);
	FS.update_path(fname, "$game_textures$", fname);

	// Clamp image dimensions
	int actual_width = Device.dwWidth;
	int actual_height = Device.dwHeight;
	int width = dimensions.x;
	int height = dimensions.y;
	clamp(width, 0, actual_width);
	clamp(height, 0, actual_height);

	ID3DResource* pSrcTexture;
	HW.pBaseRT->GetResource(&pSrcTexture);

	VERIFY(pSrcTexture);


#ifdef RAYLINK_DX12
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (encoding == eDXE_DXT1) format = DXGI_FORMAT_BC1_UNORM;
    if (encoding == eDXE_DXT5) format = DXGI_FORMAT_BC3_UNORM;
    if (encoding == eDXE_BC7) format = DXGI_FORMAT_BC7_UNORM;
    CaptureDds(pSrcTexture, width ? UINT(width) : Device.dwWidth, height ? UINT(height) : Device.dwHeight,
        format, fname, nullptr);
    _RELEASE(pSrcTexture);
#else
	DXGI_FORMAT dx_encoding;
	clamp(encoding, eDXE_A8R8G8B8, eDXE_DXT5);
	switch (encoding)
	{
	case IRender_interface::eDXE_A8R8G8B8: 
	{
		dx_encoding = DXGI_FORMAT_R8G8B8A8_UNORM;
	}
	break;
	case IRender_interface::eDXE_DXT1: 
	{
		dx_encoding = DXGI_FORMAT_BC1_UNORM;
	}
	break;
	case IRender_interface::eDXE_DXT5: 
	{
		dx_encoding = DXGI_FORMAT_BC5_UNORM;
	}
	break;
	case IRender_interface::eDXE_BC7:
	{
		dx_encoding = DXGI_FORMAT_BC7_UNORM;
	}
	break;
	default:
		dx_encoding = DXGI_FORMAT_R8G8B8A8_UNORM;
		break;
	}

	ID3DTexture2D* pSrcSmallTexture;

	D3D_TEXTURE2D_DESC desc;
	ZeroMemory(&desc, sizeof(desc));
	desc.Width = u32(width);
	desc.Height = u32(height);
	desc.MipLevels = encoding == eDXE_A8R8G8B8 ? 0: 1;
	desc.ArraySize = 1;
	desc.Format = dx_encoding;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D_USAGE_DEFAULT;
	desc.BindFlags = D3D10_BIND_SHADER_RESOURCE;
	CHK_DX(HW.pDevice->CreateTexture2D(&desc, NULL, &pSrcSmallTexture));

	//	D3DX10_TEXTURE_LOAD_INFO *pLoadInfo

#ifdef USE_DX11
	CHK_DX(D3DX11LoadTextureFromTexture(HW.pContext, pSrcTexture,
		NULL, pSrcSmallTexture));
#else
	CHK_DX(D3DX10LoadTextureFromTexture(pSrcTexture,
		NULL, pSrcSmallTexture));
#endif

	

	// save (logical & physical)
	ID3DBlob* saved = 0;
#ifdef USE_DX11
	HRESULT hr = D3DX11SaveTextureToMemory(HW.pContext, pSrcSmallTexture, D3DX11_IFF_DDS, &saved, 0);
#else
	HRESULT hr = D3DX10SaveTextureToMemory(pSrcSmallTexture, D3DX10_IFF_DDS, &saved, 0);
	//HRESULT hr					= D3DXSaveTextureToFileInMemory (&saved,D3DXIFF_DDS,texture,0);
#endif
	if (hr == D3D_OK)
	{
		IWriter* fs = FS.w_open(fname);
		if (fs)
		{
			fs->w(saved->GetBufferPointer(), (u32)saved->GetBufferSize());
			FS.w_close(fs);
		}
	}
	_RELEASE(saved);

	// cleanup
	_RELEASE(pSrcSmallTexture);
#endif
}
#else //DX
// Antglobes: Export Screenshot Func + variable resolution & encoding
void CRender::TakeScreenshot(LPCSTR path, Fvector2 dimensions, DxEncoding encoding)
{
	if (!Device.b_is_Ready) return;
	
	string_path fname;
	if (0 == strext(path)) strconcat(sizeof(fname), fname, path, ".dds");
	else xr_strcpy(fname, sizeof(fname), path);
	FS.update_path(fname, "$game_textures$", fname);

	// Clamp image dimensions
	int actual_width = Device.dwWidth;
	int actual_height = Device.dwHeight;
	int width = int(dimensions.x);
	int height = int(dimensions.y);
	clamp(width, 0, actual_width);
	clamp(height, 0, actual_height);

	// antglobes: dx encoding
	D3DFORMAT dx_encoding;
	switch (encoding)
	{
	case IRender_interface::eDXE_A8R8G8B8: {
		dx_encoding = D3DFMT_A8R8G8B8;
	}
	break;
	case IRender_interface::eDXE_DXT1: {
		dx_encoding = D3DFMT_DXT1;
	}
	break;
	case IRender_interface::eDXE_DXT5: {
		dx_encoding = D3DFMT_DXT5;
	}
	break;
	default:
		dx_encoding = D3DFMT_A8R8G8B8;
		break;
	}
	// Antglobes: DDS Image Prep from ScreenshotImpl

	// Create temp-surface
	IDirect3DSurface9* pFB;
	D3DLOCKED_RECT D;
	HRESULT hr = HW.pDevice->CreateOffscreenPlainSurface(Device.dwWidth, Device.dwHeight, HW.DevPP.BackBufferFormat,
		D3DPOOL_SYSTEMMEM, &pFB, nullptr);
	if (FAILED(hr)) return;

	hr = HW.pDevice->GetRenderTargetData(HW.pBaseRT, pFB);
	if (FAILED(hr)) goto _end_;

	hr = pFB->LockRect(&D, 0, D3DLOCK_NOSYSLOCK);
	if (FAILED(hr)) goto _end_;
	// Image processing (gamma-correct)
	u32* pPixel = (u32*)D.pBits;
	u32* pEnd = pPixel + (Device.dwWidth * Device.dwHeight);
	//	Kill alpha
	for (; pPixel != pEnd; pPixel++)
	{
		u32 p = *pPixel;
		*pPixel = color_xrgb(color_get_R(p), color_get_G(p), color_get_B(p));
	}

	hr = pFB->UnlockRect();
	if (hr != D3D_OK) goto _end_;
	// texture width/height = resolution
	ID3DTexture2D* texture = NULL;
	hr = D3DXCreateTexture(HW.pDevice, u32(width), u32(height), 1, 0, dx_encoding, D3DPOOL_SCRATCH,
		&texture);
	if (hr != D3D_OK) goto _end_;
	if (NULL == texture) goto _end_;
	// resize&convert to surface
	IDirect3DSurface9* surface = 0;
	hr = texture->GetSurfaceLevel(0, &surface);
	if (hr != D3D_OK) goto _end_;
	VERIFY(surface);

	hr = D3DXLoadSurfaceFromSurface(surface, 0, 0, pFB, 0, 0, D3DX_DEFAULT, 0);
	_RELEASE(surface);
	if (hr != D3D_OK) goto _end_;
	// save (logical & physical)
	ID3DBlob* saved = 0;
	hr = D3DXSaveTextureToFileInMemory(&saved, D3DXIFF_DDS, texture, 0);
	if (hr != D3D_OK) goto _end_;

	IWriter* fs = FS.w_open(fname);
	if (fs)
	{
		fs->w(saved->GetBufferPointer(), saved->GetBufferSize());
		FS.w_close(fs);
	}
	_RELEASE(saved);

	// cleanup
	_RELEASE(texture);

_end_:
	_RELEASE(pFB);
}
#endif