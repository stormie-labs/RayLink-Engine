// dx10HW.cpp: implementation of the DX10 specialisation of CHW.
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#pragma hdrstop

#pragma warning(disable:4995)
#include <d3dx9.h>
#ifdef USE_DX11
# include <d3d11_4.h>
# include <dxgi1_5.h>
#endif
#pragma warning(default:4995)
#include "../xrRender/HW.h"
#include "../../xrEngine/XR_IOConsole.h"
#include "../../xrEngine/renderdoc_integration.h"
#include "../../Include/xrAPI/xrAPI.h"
#include "../xrRender/xrRender_console.h"
#include "../../xrCore/gpu_device_lost.h" // RayLink: the note on a lost device (install_device_lost_note)
#include "../../xrCoop/coop_device_rules.h" // choose_video_mode: the swap chain's size (selectResolution)

#include "StateManager\dx10SamplerStateCache.h"
#include "StateManager\dx10StateCache.h"

#ifndef _EDITOR
void fill_vid_mode_list(CHW* _hw);
void free_vid_mode_list();

void fill_render_mode_list();
void free_render_mode_list();
#else
void	fill_vid_mode_list			(CHW* _hw)	{}
void	free_vid_mode_list			()			{}
void	fill_render_mode_list		()			{}
void	free_render_mode_list		()			{}
#endif

CHW HW;

#if defined(USE_DX11)
// xr_gpu (xrCore, no Windows headers) spells the codes out; here the SDK's own values check them.
static_assert(xr_gpu::code_ok == S_OK, "xr_gpu::code_ok");
static_assert(xr_gpu::code_invalid_call == DXGI_ERROR_INVALID_CALL, "xr_gpu::code_invalid_call");
static_assert(xr_gpu::code_device_removed == DXGI_ERROR_DEVICE_REMOVED, "xr_gpu::code_device_removed");
static_assert(xr_gpu::code_device_hung == DXGI_ERROR_DEVICE_HUNG, "xr_gpu::code_device_hung");
static_assert(xr_gpu::code_device_reset == DXGI_ERROR_DEVICE_RESET, "xr_gpu::code_device_reset");
static_assert(xr_gpu::code_driver_internal_error == DXGI_ERROR_DRIVER_INTERNAL_ERROR, "xr_gpu::code_driver_internal_error");
static_assert(xr_gpu::code_out_of_memory == E_OUTOFMEMORY, "xr_gpu::code_out_of_memory");

// RayLink (crash triage, 2026-11-25, report RL-5TE8-EFGE): why the device was lost, for the log and the FATAL
// (xrDebug::set_device_lost_note). Set only for the hardware device of CreateDevice, cleared in DestroyDevice before the
// device goes. The adapter is the device's own (D3D11CreateDevice takes the default adapter, not m_pAdapter), asked once at
// creation: the crash path only reads it. IDXGIAdapter3 needs Windows 10; without it the note has no memory part.
static IDXGIAdapter3* s_device_lost_adapter = nullptr;

static bool renderer_device_lost_note(long /*code*/, char* out, unsigned int out_size)
{
    ID3D11Device1* const device = HW.pDevice;
    if (!device)
        return false;
    const HRESULT reason = device->GetDeviceRemovedReason();
    DXGI_QUERY_VIDEO_MEMORY_INFO memory = {};
    IDXGIAdapter3* const adapter = s_device_lost_adapter;
    const bool have_memory =
        adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memory));
    xr_gpu::format_note(out, out_size, reason, have_memory, memory.CurrentUsage, memory.Budget);
    return true;
}

static void install_device_lost_note(ID3D11Device* device)
{
    _RELEASE(s_device_lost_adapter);
    IDXGIDevice* dxgi_device = nullptr;
    if (SUCCEEDED(device->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi_device)))
    {
        IDXGIAdapter* adapter = nullptr;
        if (SUCCEEDED(dxgi_device->GetAdapter(&adapter)))
        {
            if (FAILED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), (void**)&s_device_lost_adapter)))
                s_device_lost_adapter = nullptr;
            adapter->Release();
        }
        dxgi_device->Release();
    }
    Debug.set_device_lost_note(renderer_device_lost_note);
}

// Only the hook goes: the adapter stays until the next install (or the process end), so a crash on another thread while
// the device goes cannot reach a released adapter (review of 2026-11-25).
static void remove_device_lost_note()
{
    Debug.set_device_lost_note(nullptr);
}
#endif // USE_DX11

//	DX10: Don't neeed this?
/*
#ifdef DEBUG
IDirect3DStateBlock9*	dwDebugSB = 0;
#endif
*/

CHW::CHW() :
    //	hD3D(NULL),
	//pD3D(NULL),
	m_pAdapter(0),
	m_pOutput(nullptr),
	pDevice(NULL),
#if defined(USE_DX11)
	m_move_window(true),
	pAnnotation(nullptr)
#else
    m_move_window(true)
#endif
//pBaseRT(NULL),
//pBaseZB(NULL)
{
    Device.seqAppActivate.Add(this);
    Device.seqAppDeactivate.Add(this);
}

CHW::~CHW()
{
    Device.seqAppActivate.Remove(this);
    Device.seqAppDeactivate.Remove(this);
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

void CHW::AcquireDefaultOutput()
{
    VERIFY(m_pAdapter);
    R_CHK(m_pAdapter->EnumOutputs(0, &m_pOutput));
}

IDXGIOutput* CHW::FindOutputOnCurrentAdapter(HMONITOR hMon)
{
    if (!m_pAdapter || !hMon)
        return nullptr;

    UINT oi = 0;
    IDXGIOutput* pOut = nullptr;
    while (m_pAdapter->EnumOutputs(oi, &pOut) != DXGI_ERROR_NOT_FOUND)
    {
        DXGI_OUTPUT_DESC desc;
        if (SUCCEEDED(pOut->GetDesc(&desc)) && desc.Monitor == hMon)
        {
            return pOut;
        }
        _RELEASE(pOut);
        ++oi;
    }
    return nullptr;
}

#if defined(USE_DX11)
void CHW::SelectAdapterAndOutput(HMONITOR hTargetMonitor)
{
    m_pAdapter = nullptr;
    m_pOutput  = nullptr;

    // Iterate adapters x outputs; pick the pair whose output owns hTargetMonitor.
    for (UINT ai = 0;; ++ai)
    {
        IDXGIAdapter1* adapter = nullptr;
        if (m_pFactory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND)
            break;

        for (UINT oi = 0;; ++oi)
        {
            IDXGIOutput* output = nullptr;
            if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND)
                break;

            DXGI_OUTPUT_DESC desc;
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == hTargetMonitor)
            {
                m_pAdapter = adapter;
                m_pOutput  = output;
                return;
            }
            output->Release();
        }
        adapter->Release();
    }

    Msg("!HW: selected monitor not found on any adapter, falling back to default");
    R_CHK(m_pFactory->EnumAdapters1(0, &m_pAdapter));
    AcquireDefaultOutput();
}
#endif

void CHW::CreateD3D()
{
    /*	Partially implemented dynamic load
    LPCSTR		_name			= "d3d10.dll";

    hD3D            			= LoadLibrary(_name);

    //	If library can't be loaded computer don't support DirectX 10 at all
    if (!hD3D)					return;
    //	check if adapter support Direc3D 10 interface

    typedef HRESULT _CreateDXGIFactory( REFIID riid,	void **ppFactory);

	_CreateDXGIFactory  *CreateFactory = (_CreateDXGIFactory*)GetProcAddress(hD3D,"CreateDXGIFactory");
	R_ASSERT(CreateFactory);

    IDXGIFactory * pFactory;
    R_CHK( CreateFactory(__uuidof(IDXGIFactory), (void**)(&pFactory)) );
    pFactory->EnumAdapters(0, &m_pAdapter);
    pFactory->Release();
    */

#if defined(USE_DX11)
    R_CHK(CreateDXGIFactory2(0, IID_PPV_ARGS(&m_pFactory)));
#elif defined(USE_DX10)
    IDXGIFactory* pFactory;
    R_CHK(CreateDXGIFactory(__uuidof(IDXGIFactory), (void**)(&pFactory)));
#endif

    m_pAdapter    = 0;
    m_pOutput     = nullptr;
    m_bUsePerfhud = false;

#ifndef MASTER_GOLD
    // Look for 'NVIDIA NVPerfHUD' adapter
    // If it is present, override default settings
    UINT i = 0;
#if defined(USE_DX11)
    while (m_pFactory->EnumAdapters1(i, &m_pAdapter) != DXGI_ERROR_NOT_FOUND)
#elif defined(USE_DX10)
    while (pFactory->EnumAdapters(i, &m_pAdapter) != DXGI_ERROR_NOT_FOUND)
#endif
    {
        DXGI_ADAPTER_DESC desc;
        m_pAdapter->GetDesc(&desc);
		if(!wcscmp(desc.Description,L"NVIDIA PerfHUD"))
		{
            m_bUsePerfhud = true;
            AcquireDefaultOutput();
            break;
		}
		else
		{
            m_pAdapter->Release();
            m_pAdapter = 0;
        }
        ++i;
    }
#endif	//	MASTER_GOLD

    if (!m_pAdapter) {
#if defined(USE_DX11)
        SelectAdapterAndOutput(MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY));
#elif defined(USE_DX10)
        const HMONITOR hTarget = MonitorFromWindow(m_hWnd, MONITOR_DEFAULTTOPRIMARY);
        bool found = false;
        for (UINT ai = 0; !found; ++ai)
        {
            IDXGIAdapter* adapter = nullptr;
            if (pFactory->EnumAdapters(ai, &adapter) == DXGI_ERROR_NOT_FOUND)
                break;

            for (UINT oi = 0; !found; ++oi)
            {
                IDXGIOutput* output = nullptr;
                if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND)
                    break;

                DXGI_OUTPUT_DESC desc;
                if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == hTarget)
                {
                    m_pAdapter = adapter;
                    m_pOutput  = output;
                    found = true;
                    break;
                }
                output->Release();
            }
            if (!found)
                adapter->Release();
        }

        if (!found)
        {
            Msg("!HW: selected monitor not found on any adapter, falling back to default (DX10)");
            R_CHK(pFactory->EnumAdapters(0, &m_pAdapter));
            AcquireDefaultOutput();
        }
#endif
    }

#if defined(USE_DX11)
    // when using FLIP_* present modes, to disable DWM vsync we have to use DXGI_PRESENT_ALLOW_TEARING with ->Present()
    // when vsync is off (PresentInterval = 0) and only when in window mode
    // store whether we can use the flag for later use (swapchain creation, buffer resize, present call)

    // TODO: On some PC configurations (versions of Windows, graphics drivers, currently unknown what exactly) this isn't
    // sufficient to disable the DWM vsync when the game is launched in a windowed mode, however if the user switches from
    // borderless/windowed -> exclusive fullscreen -> borderless/windowed then it seems to work correctly.
    // Worth investigating why this is occurring
    //
    // Configuration where this occurs:
    // - Windows 10 Enterprise LTSC, 21H2, 19044.4894
    // - NVIDIA driver version 560.94
    {
        HRESULT hr;

        IDXGIFactory5* factory5 = nullptr;
        hr = m_pFactory->QueryInterface(&factory5);

        if (SUCCEEDED(hr) && factory5) {
            BOOL supports_vrr = FALSE;
            hr = factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &supports_vrr, sizeof(supports_vrr));

            m_SupportsVRR = (SUCCEEDED(hr) && supports_vrr);

            factory5->Release();
        } else {
            m_SupportsVRR = false;
        }
    }
#endif

#ifdef USE_DX10
    pFactory->Release();
#endif

    /*
	R_ASSERT2	           	 	(hD3D,"Can't find 'd3d10.dll'\nPlease install latest version of DirectX before running this program");
	typedef IDirect3D9 * WINAPI _Direct3DCreate9(UINT SDKVersion);
	_Direct3DCreate9* createD3D	= (_Direct3DCreate9*)GetProcAddress(hD3D,"Direct3DCreate9");	R_ASSERT(createD3D);
	this->pD3D 					= createD3D( D3D_SDK_VERSION );
	R_ASSERT2					(this->pD3D,"Please install DirectX 9.0c");
    */
}

void CHW::DestroyD3D()
{
    //_RELEASE					(this->pD3D);

    _SHOW_REF("refCount:m_pOutput", m_pOutput);
    _RELEASE(m_pOutput);

    _SHOW_REF("refCount:m_pAdapter", m_pAdapter);
    _RELEASE(m_pAdapter);

#if defined(USE_DX11)
    _SHOW_REF("refCount:m_pFactory", m_pFactory);
    _RELEASE(m_pFactory);
#endif

    //	FreeLibrary(hD3D);
}

extern u32 g_screenmode;

void CHW::CreateDevice(HWND hwnd, bool move_window)
{
#if defined(USE_DX10) || defined(USE_DX11)
    m_hWnd = hwnd;
#endif
    m_move_window = move_window;

#if defined(USE_DX11)
    // coop: a server's process takes its WARP device before CreateD3D: that device needs no adapter and no display output,
    // and CreateD3D's output query is fatal where Windows gives none (a disconnected session, a machine without a monitor)
    if (g_dedicated_server)
    {
        CreateHeadless();
        return;
    }
#endif

    CreateD3D();

    /* Partially implemented dynamic load
    typedef HRESULT _D3DxxCreateDeviceAndSwapChain(
        IDXGIAdapter *pAdapter,
        D3Dxx_DRIVER_TYPE DriverType,
        HMODULE Software,
        UINT Flags,
        UINT SDKVersion,
        DXGI_SWAP_CHAIN_DESC *pSwapChainDesc,
        IDXGISwapChain **ppSwapChain,
        ID3DxxDevice **ppDevice
        );



    _D3DxxCreateDeviceAndSwapChain *CreateDeviceAndSwapChain =
        (_D3DxxCreateDeviceAndSwapChain*)
        GetProcAddress(hD3D,"D3DxxCreateDeviceAndSwapChain");
    R_ASSERT(CreateDeviceAndSwapChain);
    */

    // TODO: DX10: Create appropriate initialization

    // General - select adapter and device
    BOOL bWindowed = (g_screenmode != 2);

    m_DriverType = Caps.bForceGPU_REF ? D3D_DRIVER_TYPE_REFERENCE : D3D_DRIVER_TYPE_HARDWARE;

    if (m_bUsePerfhud)
        m_DriverType = D3D_DRIVER_TYPE_REFERENCE;

    //	For DirectX 10 adapter is already created in create D3D.
    /*
    //. #ifdef DEBUG
    // Look for 'NVIDIA NVPerfHUD' adapter
    // If it is present, override default settings
    for (UINT Adapter=0;Adapter<pD3D->GetAdapterCount();Adapter++)	{
        D3DADAPTER_IDENTIFIER9 Identifier;
        HRESULT Res=pD3D->GetAdapterIdentifier(Adapter,0,&Identifier);
        if (SUCCEEDED(Res) && (xr_strcmp(Identifier.Description,"NVIDIA PerfHUD")==0))
        {
            DevAdapter	=Adapter;
            DevT		=D3DDEVTYPE_REF;
            break;
        }
    }
    //. #endif
    */

    // Display the name of video board
    DXGI_ADAPTER_DESC Desc;
    R_CHK(m_pAdapter->GetDesc(&Desc));
    //	Warning: Desc.Description is wide string
    Msg("* GPU [vendor:%X]-[device:%X]: %S", Desc.VendorId, Desc.DeviceId, Desc.Description);
    /*
    // Display the name of video board
    D3DADAPTER_IDENTIFIER9	adapterID;
    R_CHK	(pD3D->GetAdapterIdentifier(DevAdapter,0,&adapterID));
	Msg		("* GPU [vendor:%X]-[device:%X]: %s",adapterID.VendorId,adapterID.DeviceId,adapterID.Description);

    u16	drv_Product		= HIWORD(adapterID.DriverVersion.HighPart);
    u16	drv_Version		= LOWORD(adapterID.DriverVersion.HighPart);
    u16	drv_SubVersion	= HIWORD(adapterID.DriverVersion.LowPart);
    u16	drv_Build		= LOWORD(adapterID.DriverVersion.LowPart);
	Msg		("* GPU driver: %d.%d.%d.%d",u32(drv_Product),u32(drv_Version),u32(drv_SubVersion), u32(drv_Build));
    */

    /*
    Caps.id_vendor	= adapterID.VendorId;
    Caps.id_device	= adapterID.DeviceId;
    */

    Caps.id_vendor = Desc.VendorId;
    Caps.id_device = Desc.DeviceId;

    /*
    // Retreive windowed mode
    D3DDISPLAYMODE mWindowed;
    R_CHK(pD3D->GetAdapterDisplayMode(DevAdapter, &mWindowed));

    */
    // Select back-buffer & depth-stencil format
    D3DFORMAT& fTarget = Caps.fTarget;
	D3DFORMAT& fDepth = Caps.fDepth;

    //	HACK: DX10: Embed hard target format.
    fTarget = D3DFMT_X8R8G8B8; //	No match in DX10. D3DFMT_A8B8G8R8->DXGI_FORMAT_R8G8B8A8_UNORM
	fDepth = selectDepthStencil(fTarget);
    /*
    if (bWindowed)
    {
        fTarget = mWindowed.Format;
        R_CHK(pD3D->CheckDeviceType	(DevAdapter,DevT,fTarget,fTarget,TRUE));
        fDepth  = selectDepthStencil(fTarget);
    } else {
        switch (psCurrentBPP) {
        case 32:
            fTarget = D3DFMT_X8R8G8B8;
            if (SUCCEEDED(pD3D->CheckDeviceType(DevAdapter,DevT,fTarget,fTarget,FALSE)))
                break;
            fTarget = D3DFMT_A8R8G8B8;
            if (SUCCEEDED(pD3D->CheckDeviceType(DevAdapter,DevT,fTarget,fTarget,FALSE)))
                break;
            fTarget = D3DFMT_R8G8B8;
            if (SUCCEEDED(pD3D->CheckDeviceType(DevAdapter,DevT,fTarget,fTarget,FALSE)))
                break;
            fTarget = D3DFMT_UNKNOWN;
            break;
        case 16:
        default:
            fTarget = D3DFMT_R5G6B5;
            if (SUCCEEDED(pD3D->CheckDeviceType(DevAdapter,DevT,fTarget,fTarget,FALSE)))
                break;
            fTarget = D3DFMT_X1R5G5B5;
            if (SUCCEEDED(pD3D->CheckDeviceType(DevAdapter,DevT,fTarget,fTarget,FALSE)))
                break;
            fTarget = D3DFMT_X4R4G4B4;
            if (SUCCEEDED(pD3D->CheckDeviceType(DevAdapter,DevT,fTarget,fTarget,FALSE)))
                break;
            fTarget = D3DFMT_UNKNOWN;
            break;
        }
        fDepth  = selectDepthStencil(fTarget);
    }


    if ((D3DFMT_UNKNOWN==fTarget) || (D3DFMT_UNKNOWN==fTarget))	{
		Msg					("Failed to initialize graphics hardware.\nPlease try to restart the game.");
		xrLogger::FlushLog();
		MessageBox			(NULL,"Failed to initialize graphics hardware.\nPlease try to restart the game.","Error!",MB_OK|MB_ICONERROR);
		TerminateProcess	(GetCurrentProcess(),0);
    }

    */

    // Set up the presentation parameters

#if defined(USE_DX11)
    DXGI_SWAP_CHAIN_DESC1& sd = m_ChainDesc;
    ZeroMemory(&sd, sizeof(sd));

    DXGI_SWAP_CHAIN_FULLSCREEN_DESC& sd_fullscreen = m_ChainDescFullscreen;
    ZeroMemory(&sd_fullscreen, sizeof(sd_fullscreen));
#elif defined(USE_DX10)
    DXGI_SWAP_CHAIN_DESC& sd = m_ChainDesc;
    ZeroMemory(&sd, sizeof(sd));
#endif

#if defined(USE_DX11)
    selectResolution(sd.Width, sd.Height, bWindowed);
    sd_fullscreen.Windowed = bWindowed;
#elif defined(USE_DX10)
    selectResolution(sd.BufferDesc.Width, sd.BufferDesc.Height, bWindowed);
#endif

    // Back buffer
    //.	P.BackBufferWidth		= dwWidth;
    //. P.BackBufferHeight		= dwHeight;
    //	TODO: DX10: implement dynamic format selection
    //sd.BufferDesc.Format		= fTarget;

#if defined(USE_DX11)
    sd.AlphaMode   = DXGI_ALPHA_MODE_IGNORE;
    sd.Format      = ps_r4_hdr10_on ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
#elif defined(USE_DX10)
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
#endif
    sd.BufferCount = 2;

    // Multisample
	sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;

    // Windoze
	//P.SwapEffect			= bWindowed?D3DSWAPEFFECT_COPY:D3DSWAPEFFECT_DISCARD;
	//P.hDeviceWindow			= m_hWnd;
	//P.Windowed				= bWindowed;

#if defined(USE_DX11)
    // Required for HDR, provides better performance in windowed/borderless mode
    // https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
#elif defined(USE_DX10)
    if (sd.BufferCount > 1)
        sd.SwapEffect = DXGI_SWAP_EFFECT_SEQUENTIAL;
    else
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    sd.OutputWindow = hwnd;
    sd.Windowed = bWindowed;
#endif

    // Depth/stencil
    // DX10 don't need this?
	//P.EnableAutoDepthStencil= TRUE;
	//P.AutoDepthStencilFormat= fDepth;
	//P.Flags					= 0;	//. D3DPRESENTFLAG_DISCARD_DEPTHSTENCIL;

    // Refresh rate
	//P.PresentationInterval	= D3DPRESENT_INTERVAL_IMMEDIATE;
	//if( !bWindowed )		P.FullScreen_RefreshRateInHz	= selectRefresh	(P.BackBufferWidth, P.BackBufferHeight,fTarget);
	//else					P.FullScreen_RefreshRateInHz	= D3DPRESENT_RATE_DEFAULT;

	if (bWindowed) {
        // TODO: fix this, shouldn't just default to 60hz
#if defined(USE_DX11)
        sd_fullscreen.RefreshRate.Numerator   = 60;
        sd_fullscreen.RefreshRate.Denominator = 1;
#elif defined(USE_DX10)
        sd.BufferDesc.RefreshRate.Numerator = 60;
		sd.BufferDesc.RefreshRate.Denominator = 1;
#endif
    } else {
#if defined(USE_DX11)
		sd_fullscreen.RefreshRate = selectRefresh(sd.Width, sd.Height, sd.Format);
#elif defined(USE_DX10)
        sd.BufferDesc.RefreshRate = selectRefresh(sd.BufferDesc.Width, sd.BufferDesc.Height, sd.BufferDesc.Format);
#endif
    }

    //	Additional set up
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.Flags       = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;

#if defined(USE_DX11)
    if (m_SupportsVRR) {
        sd.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }
#endif

    UINT createDeviceFlags = 0;
#ifdef DEBUG
	//createDeviceFlags |= D3Dxx_CREATE_DEVICE_DEBUG;
#endif
    HRESULT R = S_OK; // coop: the DX11 path reports failures through R_CHK and never sets R; the check below must not read
                      // an uninitialized value (a garbage negative one would end the game at start)
    // Create the device
    //	DX10 don't need it?
	//u32 GPU		= selectGPU();
#ifdef USE_DX11
    D3D_FEATURE_LEVEL pFeatureLevels[] = {
        // D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        // D3D_FEATURE_LEVEL_10_1,
        // D3D_FEATURE_LEVEL_10_0,
    };

    UINT create_device_flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    if (Core.ParamsData.test(ECoreParams::dxgi_dbg)) {
        // enables d3d11 debug layer validation and output
        // viewable in VS debugger `Output > Debug` view or using a tool like Sysinternals DebugView
        create_device_flags |= D3D11_CREATE_DEVICE_DEBUG;
    }

    // create device
    ID3D11Device* device;
    ID3D11DeviceContext* context;
    R_CHK(D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        create_device_flags,
        pFeatureLevels,
        1,
        D3D11_SDK_VERSION,
        &device,
        &FeatureLevel,
        &context));

    R_CHK(device->QueryInterface(&pDevice));
    R_CHK(context->QueryInterface(&pContext));

    _RELEASE(device);
    _RELEASE(context);

    install_device_lost_note(pDevice); // RayLink: a lost device says why (above)

    // create swapchain
    R_CHK(m_pFactory->CreateSwapChainForHwnd(pDevice, m_hWnd, &sd, &sd_fullscreen, NULL, &m_pSwapChain));

    // setup colorspace
    // HDR10 (U10 output) -> DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
    // SDR   (U8 output)  -> DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709
    // TODO: SDR 10-bit?
    IDXGISwapChain3* swapchain3;
    R_CHK(m_pSwapChain->QueryInterface(&swapchain3));

    if (ps_r4_hdr10_on) {
        UINT color_space_supported = 0;
        R_CHK(swapchain3->CheckColorSpaceSupport(
            DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020,
            &color_space_supported));

        if (color_space_supported & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) {
            R_CHK(swapchain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020));
        } else {
            Log("HDR10 color space unsupported, failed to enable HDR10 output");
            R_CHK(swapchain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));
        }
    } else {
        R_CHK(swapchain3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709));
    }

    _RELEASE(swapchain3);

    R_CHK(pContext->QueryInterface(__uuidof(ID3DUserDefinedAnnotation), (void**)&pAnnotation));

    renderdoc_set_active_window(pDevice, m_hWnd);

#else
	R = D3DX10CreateDeviceAndSwapChain(m_pAdapter,
        m_DriverType,
        NULL,
        createDeviceFlags,
        &sd,
        &m_pSwapChain,
        &pDevice);

	pContext = pDevice;
    FeatureLevel = D3D_FEATURE_LEVEL_10_0;
	if (!FAILED(R))
	{
        D3DX10GetFeatureLevel1(pDevice, &pDevice1);
        FeatureLevel = D3D_FEATURE_LEVEL_10_1;
    }
    pContext1 = pDevice1;
#endif

    /*
    if (FAILED(R))	{
        R	= HW.pD3D->CreateDevice(	DevAdapter,
            DevT,
            m_hWnd,
            GPU | D3DCREATE_MULTITHREADED,	//. ? locks at present
            &P,
            &pDevice );
    }
    */
	//if (D3DERR_DEVICELOST==R)	{
	if (FAILED(R))
	{
        // Fatal error! Cannot create rendering device AT STARTUP !!!
        Msg("Failed to initialize graphics hardware.\n"
            "Please try to restart the game.\n"
		    "CreateDevice returned 0x%08x", R
		);
        xrLogger::FlushLog();
		MessageBox(NULL, "Failed to initialize graphics hardware.\nPlease try to restart the game.", "Error!",
            MB_OK | MB_ICONERROR);
        TerminateProcess(GetCurrentProcess(), 0);
    };
    R_CHK(R);

    _SHOW_REF("* CREATE: DeviceREF:", HW.pDevice);
    /*
    switch (GPU)
    {
    case D3DCREATE_SOFTWARE_VERTEXPROCESSING:
        Log	("* Vertex Processor: SOFTWARE");
        break;
    case D3DCREATE_MIXED_VERTEXPROCESSING:
        Log	("* Vertex Processor: MIXED");
        break;
    case D3DCREATE_HARDWARE_VERTEXPROCESSING:
        Log	("* Vertex Processor: HARDWARE");
        break;
    case D3DCREATE_HARDWARE_VERTEXPROCESSING|D3DCREATE_PUREDEVICE:
        Log	("* Vertex Processor: PURE HARDWARE");
        break;
    }
    */

    // Capture misc data
    //	DX10: Don't neeed this?
	//#ifdef DEBUG
    //	R_CHK	(pDevice->CreateStateBlock			(D3DSBT_ALL,&dwDebugSB));
	//#endif
    //	Create render target and depth-stencil views here

    // NOTE: this seems required to get the default render target to match the swap chain resolution
    // probably the sequence ResizeTarget, ResizeBuffers, and UpdateViews is important
    
    // u32	memory									= pDevice->GetAvailableTextureMem	();
    if (Core.ParamsData.test(ECoreParams::dxgi_old)) {
        Msg("* %s enabled", "dxgi-old");
        UpdateViews();
        size_t memory = Desc.DedicatedVideoMemory;
        Msg("*     Texture memory: %d M", memory / (1024 * 1024));

#ifndef _EDITOR
        updateWindowProps(hwnd);
        fill_vid_mode_list(this);
#endif
    } else {
        size_t memory = Desc.DedicatedVideoMemory;
        Msg("*     Texture memory: %d M", memory / (1024 * 1024));
        Reset(hwnd);
        fill_vid_mode_list(this);
    }
    

    // #ifndef _EDITOR
    //    updateWindowProps(hwnd); // Reset() does this as well
    //    fill_vid_mode_list(this);
    // #endif
}

#if defined(USE_DX11)
// Anomaly Coop: a map server (-coop_mapserver) is a windowless process that draws nothing. The renderer stays, the game needs its
// models, sectors and the objects it creates at load, so a device must exist, and this one is the cheapest that does:
// - WARP, not the hardware device: no video driver in the process (100+ MB of it, its threads, its shader cache), no VRAM of
//   the card the host plays on, nothing the game's own device could lose. Nothing is ever drawn, so its speed does not matter;
// - no swap chain: nothing to show, and CHW::Reset and updateWindowProps, which show the window and take the focus, never run.
//   Device.Begin() refuses every frame (device.cpp), so nothing reaches Present either;
// - the base targets are plain textures of 64x64: every target of CRenderTarget follows them (r4.cpp cuts the shadow map).
void CHW::CreateHeadless()
{
    constexpr u32 size = 64;

    Caps.id_vendor = 0x1414; // Microsoft, the Basic Render Driver: not the card the DXGI adapter names
    Caps.id_device = 0x8c;
    Caps.fTarget = D3DFMT_X8R8G8B8;
    Caps.fDepth = selectDepthStencil(Caps.fTarget);

    ZeroMemory(&m_ChainDesc, sizeof(m_ChainDesc));
    ZeroMemory(&m_ChainDescFullscreen, sizeof(m_ChainDescFullscreen));
    m_ChainDesc.Width = size;
    m_ChainDesc.Height = size;
    m_ChainDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    m_ChainDesc.SampleDesc.Count = 1;
    m_ChainDesc.BufferCount = 1;
    m_ChainDescFullscreen.Windowed = TRUE;
    m_DriverType = D3D_DRIVER_TYPE_WARP;
    m_SupportsVRR = false;

    const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
    ID3D11Device* device;
    ID3D11DeviceContext* context;
    R_CHK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &level, 1,
        D3D11_SDK_VERSION, &device, &FeatureLevel, &context));
    R_CHK(device->QueryInterface(&pDevice));
    R_CHK(context->QueryInterface(&pContext));
    _RELEASE(device);
    _RELEASE(context);
    R_CHK(pContext->QueryInterface(__uuidof(ID3DUserDefinedAnnotation), (void**)&pAnnotation));

    D3D_TEXTURE2D_DESC desc;
    ZeroMemory(&desc, sizeof(desc));
    desc.Width = size;
    desc.Height = size;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = m_ChainDesc.Format;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D_USAGE_DEFAULT;
    desc.BindFlags = D3D_BIND_RENDER_TARGET;
    ID3DTexture2D* texture;
    R_CHK(pDevice->CreateTexture2D(&desc, NULL, &texture));
    R_CHK(pDevice->CreateRenderTargetView(texture, NULL, &pBaseRT));
    _RELEASE(texture);

    desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    desc.BindFlags = D3D_BIND_DEPTH_STENCIL;
    R_CHK(pDevice->CreateTexture2D(&desc, NULL, &texture));
    R_CHK(pDevice->CreateDepthStencilView(texture, NULL, &pBaseZB));
    _RELEASE(texture);

    fill_vid_mode_list(this);
    Msg("* [coop] map server: WARP device, no swap chain, %ux%u targets", size, size);
}
#endif // USE_DX11

void CHW::DestroyDevice()
{
    //	Destroy state managers
    StateManager.Reset();
    RSManager.ClearStateArray();
    DSSManager.ClearStateArray();
    BSManager.ClearStateArray();
    SSManager.ClearStateArray();

    _SHOW_REF("refCount:pBaseZB", pBaseZB);
    _RELEASE(pBaseZB);

    _SHOW_REF("refCount:pBaseRT", pBaseRT);
    _RELEASE(pBaseRT);
	//#ifdef DEBUG
    //	_SHOW_REF				("refCount:dwDebugSB",dwDebugSB);
    //	_RELEASE				(dwDebugSB);
	//#endif

    //	Must switch to windowed mode to release swap chain
#if defined(USE_DX11)
    BOOL is_windowed = m_ChainDescFullscreen.Windowed;
#elif defined(USE_DX10)
    BOOL is_windowed = m_ChainDesc.Windowed;
#endif

    if (!is_windowed) {
        m_pSwapChain->SetFullscreenState(FALSE, NULL);

        if (Core.ParamsData.test(ECoreParams::dxgi_old)) {
#ifdef USE_DX11
            const auto& cd = m_ChainDesc;
            CHK_DX(m_pSwapChain->ResizeBuffers(
                cd.BufferCount,
                cd.Width,
                cd.Height,
                cd.Format,
                DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH));

            UpdateViews();
#endif
		}
    }
    _SHOW_REF("refCount:m_pSwapChain", m_pSwapChain);
    _RELEASE(m_pSwapChain);

#ifdef USE_DX11
    _RELEASE(pContext);
#endif

#ifndef USE_DX11
    _RELEASE(HW.pDevice1);
#endif
#if defined(USE_DX11)
    remove_device_lost_note(); // RayLink: before the device goes (a no-op for a device that never set it)
#endif
    _SHOW_REF("DeviceREF:", HW.pDevice);
    _RELEASE(HW.pDevice);

#if defined(USE_DX11)
    _RELEASE(pAnnotation);
#endif

    DestroyD3D();

#ifndef _EDITOR
    free_vid_mode_list();
#endif
}

//////////////////////////////////////////////////////////////////////
// Resetting device
//////////////////////////////////////////////////////////////////////
void CHW::Reset(HWND hwnd)
{
#if defined(USE_DX11)
    DXGI_SWAP_CHAIN_DESC1&           cd    = m_ChainDesc;
    DXGI_SWAP_CHAIN_FULLSCREEN_DESC& cd_fs = m_ChainDescFullscreen;
#elif defined(USE_DX10)
    DXGI_SWAP_CHAIN_DESC& cd = m_ChainDesc;
#endif

    BOOL bWindowed = (g_screenmode != 2);

#if defined(USE_DX11)
    cd_fs.Windowed = bWindowed;
#elif defined(USE_DX10)
    cd.Windowed = bWindowed;
#endif

    if (!bWindowed)
    {
        ShowWindow(hwnd, SW_SHOWNORMAL);
        SetForegroundWindow(hwnd);
    }

    m_pSwapChain->SetFullscreenState(!bWindowed, bWindowed ? NULL : m_pOutput);

#if defined(USE_DX11)
    selectResolution(cd.Width, cd.Height, bWindowed);
#elif defined(USE_DX10)
    DXGI_MODE_DESC& desc = m_ChainDesc.BufferDesc;
    selectResolution(desc.Width, desc.Height, bWindowed);
#endif

	if (bWindowed)
	{
#if defined(USE_DX11)
        // TODO: fix
		cd_fs.RefreshRate.Numerator = 60;
        cd_fs.RefreshRate.Denominator = 1;
#elif defined(USE_DX10)
		desc.RefreshRate.Numerator = 60;
		desc.RefreshRate.Denominator = 1;
#endif
	}
	else {
#if defined(USE_DX11)
        cd_fs.RefreshRate = selectRefresh(cd.Width, cd.Height, cd.Format);
#elif defined(USE_DX10)
        desc.RefreshRate = selectRefresh(desc.Width, desc.Height, desc.Format);
#endif
    }

#if defined(USE_DX11)
    DXGI_MODE_DESC mode;
    ZeroMemory(&mode, sizeof(mode));

    mode.Width       = cd.Width;
    mode.Height      = cd.Height;
    mode.Format      = cd.Format;
    mode.RefreshRate = cd_fs.RefreshRate;
    CHK_DX(m_pSwapChain->ResizeTarget(&mode));
#elif defined(USE_DX10)
    CHK_DX(m_pSwapChain->ResizeTarget(&desc));
#endif


#ifdef DEBUG
    //	_RELEASE			(dwDebugSB);
#endif
    _SHOW_REF("refCount:pBaseZB", pBaseZB);
    _SHOW_REF("refCount:pBaseRT", pBaseRT);

    _RELEASE(pBaseZB);
    _RELEASE(pBaseRT);

#if defined(USE_DX11)
    UINT flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    if (m_SupportsVRR) {
        flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
    }

    CHK_DX(m_pSwapChain->ResizeBuffers(
        cd.BufferCount,
        cd.Width,
        cd.Height,
        cd.Format,
        flags));
#elif defined(USE_DX10)
	CHK_DX(m_pSwapChain->ResizeBuffers(
		cd.BufferCount,
		desc.Width,
		desc.Height,
		desc.Format,
		DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH));
#endif

    UpdateViews();

    /*
        // Windoze
        DevPP.SwapEffect			= bWindowed?D3DSWAPEFFECT_COPY:D3DSWAPEFFECT_DISCARD;
        DevPP.Windowed				= bWindowed;
        DevPP.PresentationInterval	= D3DPRESENT_INTERVAL_IMMEDIATE;
		if( !bWindowed )		DevPP.FullScreen_RefreshRateInHz	= selectRefresh	(DevPP.BackBufferWidth,DevPP.BackBufferHeight,Caps.fTarget);
		else					DevPP.FullScreen_RefreshRateInHz	= D3DPRESENT_RATE_DEFAULT;
	#endif

        while	(TRUE)	{
            HRESULT _hr							= HW.pDevice->Reset	(&DevPP);
            if (SUCCEEDED(_hr))					break;
			Msg		("! ERROR: [%dx%d]: %s",DevPP.BackBufferWidth,DevPP.BackBufferHeight,Debug.error2string(_hr));
			Sleep	(100);
        }
        R_CHK				(pDevice->GetRenderTarget			(0,&pBaseRT));
        R_CHK				(pDevice->GetDepthStencilSurface	(&pBaseZB));
    */


	//#ifdef DEBUG
    //	R_CHK				(pDevice->CreateStateBlock			(D3DSBT_ALL,&dwDebugSB));
	//#endif

    updateWindowProps(hwnd);


    /*
#ifdef DEBUG
_RELEASE			(dwDebugSB);
#endif
_RELEASE			(pBaseZB);
_RELEASE			(pBaseRT);

BOOL	bWindowed		= !psDeviceFlags.is	(rsFullscreen);
#else
BOOL	bWindowed		= TRUE;
#endif

selectResolution		(DevPP.BackBufferWidth, DevPP.BackBufferHeight, bWindowed);
// Windoze
DevPP.SwapEffect			= bWindowed?D3DSWAPEFFECT_COPY:D3DSWAPEFFECT_DISCARD;
DevPP.Windowed				= bWindowed;
DevPP.PresentationInterval	= D3DPRESENT_INTERVAL_IMMEDIATE;
if( !bWindowed )		DevPP.FullScreen_RefreshRateInHz	= selectRefresh	(DevPP.BackBufferWidth,DevPP.BackBufferHeight,Caps.fTarget);
else					DevPP.FullScreen_RefreshRateInHz	= D3DPRESENT_RATE_DEFAULT;
#endif

while	(TRUE)	{
    HRESULT _hr							= HW.pDevice->Reset	(&DevPP);
    if (SUCCEEDED(_hr))					break;
	Msg		("! ERROR: [%dx%d]: %s",DevPP.BackBufferWidth,DevPP.BackBufferHeight,Debug.error2string(_hr));
	Sleep	(100);
}
R_CHK				(pDevice->GetRenderTarget			(0,&pBaseRT));
R_CHK				(pDevice->GetDepthStencilSurface	(&pBaseZB));
#ifdef DEBUG
R_CHK				(pDevice->CreateStateBlock			(D3DSBT_ALL,&dwDebugSB));
#endif
#ifndef _EDITOR
updateWindowProps	(hwnd);
#endif
*/
}

D3DFORMAT CHW::selectDepthStencil(D3DFORMAT fTarget)
{
    // R3 hack
#pragma todo("R3 need to specify depth format")
    return D3DFMT_D24S8;
}

extern void GetMonitorResolution(u32& horizontal, u32& vertical);
extern void GetMonitorPosition(int& x, int& y);

// The size of a borderless or fullscreen swap chain: choose_video_mode over the saved vid_mode, the output's own modes
// (vid_mode_token) and its desktop. A fullscreen size the output does not have takes the desktop and says so once per saved
// size. psCurrentVidMode is not written: the player's file keeps the size the player chose until the player picks another.
static coop::device::video_mode screen_video_mode(IDXGIOutput* output)
{
    const coop::device::video_mode saved{psCurrentVidMode[0], psCurrentVidMode[1]};
    xr_vector<coop::device::video_mode> listed;
    for (const xr_token* token = vid_mode_token; token && token->name; ++token)
    {
        coop::device::video_mode mode{0, 0};
        if (sscanf(token->name, "%ux%u", &mode.width, &mode.height) == 2)
            listed.push_back(mode);
    }
    coop::device::video_mode desktop{0, 0};
    DXGI_OUTPUT_DESC desc;
    if (output && SUCCEEDED(output->GetDesc(&desc)))
    {
        desktop.width = static_cast<unsigned>(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
        desktop.height = static_cast<unsigned>(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
    }
    const coop::device::video_mode_choice choice = coop::device::choose_video_mode(static_cast<int>(g_screenmode), saved,
        listed.empty() ? nullptr : listed.data(), static_cast<unsigned>(listed.size()), desktop);
    static coop::device::video_mode reported{0, 0};
    if (choice.desktop_instead && (reported.width != saved.width || reported.height != saved.height))
    {
        reported = saved;
        Msg("! [render] vid_mode %ux%u not supported, using the desktop mode %ux%u", saved.width, saved.height,
            choice.mode.width, choice.mode.height);
    }
    return choice.mode;
}

void CHW::selectResolution(u32& dwWidth, u32& dwHeight, BOOL bWindowed)
{
    fill_vid_mode_list(this);

    if (psCurrentVidMode[0] == 0 || psCurrentVidMode[1] == 0)
        GetMonitorResolution(psCurrentVidMode[0], psCurrentVidMode[1]);

	if (g_screenmode == 0)
	{
		RECT clientRect;
		GetClientRect(Device.m_hWnd, &clientRect);
		dwWidth = clientRect.right;
		dwHeight = clientRect.bottom;
	}
	else
	{
		const coop::device::video_mode mode = screen_video_mode(m_pOutput);
		dwWidth = mode.width;
		dwHeight = mode.height;
	}
}

//	TODO: DX10: check if we need these
/*
u32	CHW::selectPresentInterval	()
{
    D3DCAPS9	caps;
    pD3D->GetDeviceCaps(DevAdapter,DevT,&caps);

    if (!psDeviceFlags.test(rsVSync))
    {
        if (caps.PresentationIntervals & D3DPRESENT_INTERVAL_IMMEDIATE)
            return D3DPRESENT_INTERVAL_IMMEDIATE;
        if (caps.PresentationIntervals & D3DPRESENT_INTERVAL_ONE)
            return D3DPRESENT_INTERVAL_ONE;
    }
    return D3DPRESENT_INTERVAL_DEFAULT;
}

u32 CHW::selectGPU ()
{
    if (Caps.bForceGPU_SW) return D3DCREATE_SOFTWARE_VERTEXPROCESSING;

    D3DCAPS9	caps;
    pD3D->GetDeviceCaps(DevAdapter,DevT,&caps);

    if(caps.DevCaps&D3DDEVCAPS_HWTRANSFORMANDLIGHT)
    {
        if (Caps.bForceGPU_NonPure)	return D3DCREATE_HARDWARE_VERTEXPROCESSING;
        else {
			if (caps.DevCaps&D3DDEVCAPS_PUREDEVICE) return D3DCREATE_HARDWARE_VERTEXPROCESSING|D3DCREATE_PUREDEVICE;
			else return D3DCREATE_HARDWARE_VERTEXPROCESSING;
        }
        // return D3DCREATE_MIXED_VERTEXPROCESSING;
    } else return D3DCREATE_SOFTWARE_VERTEXPROCESSING;
}
*/
DXGI_RATIONAL CHW::selectRefresh(u32 dwWidth, u32 dwHeight, DXGI_FORMAT fmt)
{
    DXGI_RATIONAL res;

	res.Numerator = 60;
    res.Denominator = 1;

    float CurrentFreq = 60.0f;

	if (psDeviceFlags.is(rsRefresh60hz) || Core.ParamsData.test(ECoreParams::_60hz))
	{
        refresh_rate = 1.f / 60.f;
        return res;
    }

    xr_vector<DXGI_MODE_DESC> modes;

    VERIFY(m_pOutput);

	UINT num = 0;
    DXGI_FORMAT format = fmt;
	UINT flags = 0;

    // Get the number of display modes available
    m_pOutput->GetDisplayModeList(format, flags, &num, 0);

    // Get the list of display modes
    modes.resize(num);
    m_pOutput->GetDisplayModeList(format, flags, &num, &modes.front());

	for (u32 i = 0; i < num; ++i)
	{
        DXGI_MODE_DESC& desc = modes[i];

		if ((desc.Width == dwWidth)
			&& (desc.Height == dwHeight)
			)
		{
            VERIFY(desc.RefreshRate.Denominator);
			float TempFreq = float(desc.RefreshRate.Numerator) / float(desc.RefreshRate.Denominator);
			if (TempFreq > CurrentFreq)
			{
                CurrentFreq = TempFreq;
				res = desc.RefreshRate;
            }
        }
    }

    refresh_rate = 1.f / CurrentFreq;

    return res;
}

extern bool use_reshade;
extern bool init_reshade();
extern void unregister_reshade();

#ifdef USE_DX11
// Anomaly Coop: ResizeBuffers refuses while the pipeline still holds a view of the back buffer, and its answer was not read: GetBuffer in
// UpdateViews then ended the game on Alt-Tab (R_CHK, DXGI_ERROR_INVALID_CALL, a fullscreen game on two monitors).
template <class Chain, class Context>
static void resize_back_buffers(Chain* chain, Context* context, const DXGI_SWAP_CHAIN_DESC1& cd, UINT flags)
{
    HRESULT hr = chain->ResizeBuffers(cd.BufferCount, cd.Width, cd.Height, cd.Format, flags);
    for (int i = 0; FAILED(hr) && i < 3; ++i)
    {
        Msg("! ResizeBuffers failed: 0x%08x, the pipeline lets go of the back buffer, try %d", u32(hr), i + 1);
        context->OMSetRenderTargets(0, nullptr, nullptr);
        context->Flush();
        Sleep(100);
        hr = chain->ResizeBuffers(cd.BufferCount, cd.Width, cd.Height, cd.Format, flags);
    }
}
#endif

void CHW::OnAppActivate()
{
#if defined(USE_DX11)
    BOOL is_windowed = m_ChainDescFullscreen.Windowed;
#elif defined(USE_DX10)
    BOOL is_windowed = m_ChainDesc.Windowed;
#endif

	if (m_pSwapChain && !is_windowed)
	{
        ShowWindow(m_hWnd, SW_RESTORE);
        m_pSwapChain->SetFullscreenState(TRUE, m_pOutput);

#ifdef USE_DX11
        if (!Core.ParamsData.test(ECoreParams::dxgi_old)) {
            _SHOW_REF("refCount:pBaseZB", pBaseZB);
            _RELEASE(pBaseZB);

            _SHOW_REF("refCount:pBaseRT", pBaseRT);
            _RELEASE(pBaseRT);
        }

        const auto& cd = m_ChainDesc;

        UINT flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        if (m_SupportsVRR) {
            flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }

        resize_back_buffers(m_pSwapChain, pContext, cd, flags);

        UpdateViews();
#endif

		if (use_reshade)
            init_reshade();
    }
}

void CHW::OnAppDeactivate()
{
#if defined(USE_DX11)
    BOOL is_windowed = m_ChainDescFullscreen.Windowed;
#elif defined(USE_DX10)
    BOOL is_windowed = m_ChainDesc.Windowed;
#endif

	if (m_pSwapChain && !is_windowed)
	{
		if (use_reshade)
            unregister_reshade();
		
        m_pSwapChain->SetFullscreenState(FALSE, NULL);

#ifdef USE_DX11
        if (!Core.ParamsData.test(ECoreParams::dxgi_old)) {
            _SHOW_REF("refCount:pBaseZB", pBaseZB);
            _RELEASE(pBaseZB);

            _SHOW_REF("refCount:pBaseRT", pBaseRT);
            _RELEASE(pBaseRT);
        }

        const auto& cd = m_ChainDesc;

        UINT flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        if (m_SupportsVRR) {
            flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        }

        resize_back_buffers(m_pSwapChain, pContext, cd, flags);

        UpdateViews();
#endif

        ShowWindow(m_hWnd, SW_MINIMIZE);
    }
}


BOOL CHW::support(D3DFORMAT fmt, DWORD type, DWORD usage)
{
    //	TODO: DX10: implement stub for this code.
    VERIFY(!"Implement CHW::support");
    /*
	HRESULT hr		= pD3D->CheckDeviceFormat(DevAdapter,DevT,Caps.fTarget,usage,(D3DRESOURCETYPE)type,fmt);
	if (FAILED(hr))	return FALSE;
	else			return TRUE;
    */
    return TRUE;
}

void CHW::updateWindowProps(HWND m_hWnd)
{
    BOOL bWindowed = (g_screenmode != 2);

    // Set window properties depending on what mode were in.
	if (bWindowed)
	{
		if (m_move_window)
		{
            u32 dwWindowStyle = 0;
		    if (g_screenmode == 1)
		    {
		        dwWindowStyle |= WS_POPUP;
		    }
		    else
		    {
		        dwWindowStyle |= WS_BORDER | WS_OVERLAPPEDWINDOW;
		        if (!Core.ParamsData.test(ECoreParams::no_dialog_header))
		            dwWindowStyle |= WS_DLGFRAME | WS_SYSMENU | WS_MINIMIZEBOX;
		    }

            SetWindowLong(m_hWnd, GWL_STYLE, dwWindowStyle);
            // When moving from fullscreen to windowed mode, it is important to
            // adjust the window size after recreating the device rather than
            // beforehand to ensure that you get the window size you want.  For
            // example, when switching from 640x480 fullscreen to windowed with
            // a 1000x600 window on a 1024x768 desktop, it is impossible to set
            // the window size to 1000x600 until after the display mode has
            // changed to 1024x768, because windows cannot be larger than the
            // desktop.

		    u32 monW, monH;
		    GetMonitorResolution(monW, monH);
		    int monX, monY;
		    GetMonitorPosition(monX, monY);

		    if (psCurrentVidMode[0] == 0 || psCurrentVidMode[1] == 0)
		        GetMonitorResolution(psCurrentVidMode[0], psCurrentVidMode[1]);
		    LONG res_width = g_screenmode == 0 ? psCurrentVidMode[0] : monW;
		    LONG res_height = g_screenmode == 0 ? psCurrentVidMode[1] : monH;

		    RECT m_rcWindowBounds;
			RECT DesktopRect;

			GetClientRect(GetDesktopWindow(), &DesktopRect);

			SetRect(&m_rcWindowBounds,
                (LONG(monW) - res_width) / 2,
                (LONG(monH) - res_height) / 2,
                (monW + res_width) / 2,
                (monH + res_height) / 2);

			SetWindowPos(m_hWnd,
                HWND_NOTOPMOST,
                monX + m_rcWindowBounds.left,
                monY + m_rcWindowBounds.top,
                (m_rcWindowBounds.right - m_rcWindowBounds.left),
                (m_rcWindowBounds.bottom - m_rcWindowBounds.top),
                SWP_SHOWWINDOW | SWP_NOCOPYBITS | SWP_DRAWFRAME);
        }
	}
	else
	{
        SetWindowLong(m_hWnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    }

    ShowCursor(FALSE);
    SetForegroundWindow(m_hWnd);
    Device.UpdateCursorClip(true); // Anomaly Coop: free cursor in windowed menus (owner, 2026-10-23)
}


struct _uniq_mode
    {
	_uniq_mode(LPCSTR v): _val(v)
	{
    }

	LPCSTR _val;
	bool operator()(LPCSTR _other) { return !stricmp(_val, _other); }
};

#ifndef _EDITOR

/*
void free_render_mode_list()
{
for( int i=0; vid_quality_token[i].name; i++ )
{
xr_free					(vid_quality_token[i].name);
}
xr_free						(vid_quality_token);
vid_quality_token			= NULL;
}
*/
/*
void	fill_render_mode_list()
{
if(vid_quality_token != NULL)		return;

D3DCAPS9					caps;
CHW							_HW;
_HW.CreateD3D				();
_HW.pD3D->GetDeviceCaps		(D3DADAPTER_DEFAULT,D3DDEVTYPE_HAL,&caps);
_HW.DestroyD3D				();
u16		ps_ver_major		= u16 ( u32(u32(caps.PixelShaderVersion)&u32(0xf << 8ul))>>8 );

xr_vector<LPCSTR>			_tmp;
u32 i						= 0;
for(; i<5; ++i)
{
bool bBreakLoop = false;
switch (i)
{
case 3:		//"renderer_r2.5"
if (ps_ver_major < 3)
bBreakLoop = true;
break;
case 4:		//"renderer_r_dx10"
bBreakLoop = true;
break;
default:	;
}

if (bBreakLoop) break;

_tmp.push_back				(NULL);
LPCSTR val					= NULL;
switch (i)
{
case 0: val ="renderer_r1";			break;
case 1: val ="renderer_r2a";		break;
case 2: val ="renderer_r2";			break;
case 3: val ="renderer_r2.5";		break;
case 4: val ="renderer_r_dx10";		break; //  -)
}
_tmp.back()					= xr_strdup(val);
}
u32 _cnt								= _tmp.size()+1;
vid_quality_token						= xr_alloc<xr_token>(_cnt);

vid_quality_token[_cnt-1].id			= -1;
vid_quality_token[_cnt-1].name			= NULL;

#ifdef DEBUG
Msg("Available render modes[%d]:",_tmp.size());
#endif // DEBUG
for(u32 i=0; i<_tmp.size();++i)
{
vid_quality_token[i].id				= i;
vid_quality_token[i].name			= _tmp[i];
#ifdef DEBUG
Msg							("[%s]",_tmp[i]);
#endif // DEBUG
}
}
*/
void free_vid_mode_list()
{
	for (int i = 0; vid_mode_token[i].name; i++)
	{
        xr_free(vid_mode_token[i].name);
    }
    xr_free(vid_mode_token);
    vid_mode_token = NULL;
}

void fill_vid_mode_list(CHW* _hw)
{
	if (vid_mode_token != NULL) return;
	xr_vector<LPCSTR> _tmp;
    xr_vector<DXGI_MODE_DESC> modes;

	UINT num = 0;
	DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
	UINT flags = 0;

	// coop: a server's process has no display output (CHW::CreateDevice): its list is empty, still allocated and terminated
	if (_hw->m_pOutput)
	{
		// Get the number of display modes available
		_hw->m_pOutput->GetDisplayModeList(format, flags, &num, 0);

		// Get the list of display modes
		modes.resize(num);
		_hw->m_pOutput->GetDisplayModeList(format, flags, &num, &modes.front());
	}

	for (u32 i = 0; i < num; ++i)
	{
        DXGI_MODE_DESC& desc = modes[i];
		string32 str;

        if (desc.Width < 800)
            continue;

            xr_sprintf(str, sizeof(str), "%dx%d", desc.Width, desc.Height);

        if (_tmp.end() != std::find_if(_tmp.begin(), _tmp.end(), _uniq_mode(str)))
            continue;

        _tmp.push_back(NULL);
        _tmp.back() = xr_strdup(str);
    }


    //	_tmp.push_back				(NULL);
    //	_tmp.back()					= xr_strdup("1024x768");

    u32 _cnt = _tmp.size() + 1;

    vid_mode_token = xr_alloc<xr_token>(_cnt);

	vid_mode_token[_cnt - 1].id = -1;
    vid_mode_token[_cnt - 1].name = NULL;

#ifdef DEBUG
	Msg("Available video modes[%d]:",_tmp.size());
#endif // DEBUG
	for (u32 i = 0; i < _tmp.size(); ++i)
	{
		vid_mode_token[i].id = i;
        vid_mode_token[i].name = _tmp[i];
#ifdef DEBUG
		Msg							("[%s]",_tmp[i]);
#endif // DEBUG
    }

    /*	Old code
    if(vid_mode_token != NULL)		return;
    xr_vector<LPCSTR>	_tmp;
    u32 cnt = _hw->pD3D->GetAdapterModeCount	(_hw->DevAdapter, _hw->Caps.fTarget);

    u32 i;
    for(i=0; i<cnt;++i)
    {
        D3DDISPLAYMODE	Mode;
        string32		str;

        _hw->pD3D->EnumAdapterModes(_hw->DevAdapter, _hw->Caps.fTarget, i, &Mode);
        if(Mode.Width < 800)		continue;

        xr_sprintf						(str,sizeof(str),"%dx%d", Mode.Width, Mode.Height);

        if(_tmp.end() != std::find_if(_tmp.begin(), _tmp.end(), _uniq_mode(str)))
            continue;

        _tmp.push_back				(NULL);
        _tmp.back()					= xr_strdup(str);
    }

    u32 _cnt						= _tmp.size()+1;

    vid_mode_token					= xr_alloc<xr_token>(_cnt);

    vid_mode_token[_cnt-1].id			= -1;
    vid_mode_token[_cnt-1].name		= NULL;

#ifdef DEBUG
    Msg("Available video modes[%d]:",_tmp.size());
#endif // DEBUG
    for(i=0; i<_tmp.size();++i)
    {
        vid_mode_token[i].id		= i;
        vid_mode_token[i].name		= _tmp[i];
#ifdef DEBUG
        Msg							("[%s]",_tmp[i]);
#endif // DEBUG
    }
    */
}

void CHW::UpdateViews()
{
#if defined(USE_DX11)
    DXGI_SWAP_CHAIN_DESC1& sd = m_ChainDesc;
#elif defined(USE_DX10)
    DXGI_SWAP_CHAIN_DESC& sd = m_ChainDesc;
#endif
	HRESULT R;

    // Create a render target view
	//R_CHK	(pDevice->GetRenderTarget			(0,&pBaseRT));
    ID3DTexture2D* pBuffer;
	R = m_pSwapChain->GetBuffer(0, __uuidof( ID3DTexture2D), (LPVOID*)&pBuffer);
    R_CHK(R);

    R = pDevice->CreateRenderTargetView(pBuffer, NULL, &pBaseRT);
    pBuffer->Release();
    R_CHK(R);

    //	Create Depth/stencil buffer
    //	HACK: DX10: hard depth buffer format
	//R_CHK	(pDevice->GetDepthStencilSurface	(&pBaseZB));
	ID3DTexture2D* pDepthStencil = NULL;

    D3D_TEXTURE2D_DESC descDepth;
#if defined(USE_DX11)
	descDepth.Width  = sd.Width;
	descDepth.Height = sd.Height;
#elif defined(USE_DX10)
    descDepth.Width  = sd.BufferDesc.Width;
	descDepth.Height = sd.BufferDesc.Height;
#endif
	descDepth.MipLevels          = 1;
	descDepth.ArraySize          = 1;
	descDepth.Format             = DXGI_FORMAT_D24_UNORM_S8_UINT;
	descDepth.SampleDesc.Count   = 1;
    descDepth.SampleDesc.Quality = 0;
	descDepth.Usage              = D3D_USAGE_DEFAULT;
	descDepth.BindFlags          = D3D_BIND_DEPTH_STENCIL;
	descDepth.CPUAccessFlags     = 0;
    descDepth.MiscFlags          = 0;

	R = pDevice->CreateTexture2D(
            &descDepth,      // Texture desc
            NULL,            // Initial data
            &pDepthStencil); // [out] Texture

    R_CHK(R);

    //	Create Depth/stencil view
    R = pDevice->CreateDepthStencilView(pDepthStencil, NULL, &pBaseZB);
    R_CHK(R);

    pDepthStencil->Release();
}
#endif
