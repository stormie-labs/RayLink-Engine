#pragma once
#include "CombineTiming.h"
#include "../RayLinkFsr/Scene.h"
#include "../../xrEngine/coop/coop_lens_view.h"

namespace combine
{
struct Extent { float width, height; };

inline Extent sceneExtent(float divisor = 1.f)
{
    return {float(RayLinkFsr::SceneWidth()) / divisor, float(RayLinkFsr::SceneHeight()) / divisor};
}

inline void screenshot(CRenderTarget& target)
{
#ifdef RAYLINK_DX12
    r4gpu::Resource* color = nullptr;
    HW.pBaseRT->GetResource(&color);
    HW.pContext->CopyResource(target.t_ss_async, color);
    color->Release();
#else
    // Keep the legacy swap-chain source and reference lifetime.
    ID3DTexture2D* color = nullptr;
    HW.m_pSwapChain->GetBuffer(0, __uuidof(ID3D10Texture2D), (LPVOID*)&color);
    HW.pContext->CopyResource(target.t_ss_async, color);
#endif
}

inline void saveScene(CRenderTarget& target)
{
    auto& source = RImplementation.o.dx10_msaa ? target.rt_Generic_0_r : target.rt_Generic_0;
    HW.pContext->CopyResource(target.rt_Generic_temp->pTexture->surface_borrow(), source->pTexture->surface_borrow());
}

inline void water(CRenderTarget& target)
{
    if (!RImplementation.o.ssfx_water || Device.m_SecondViewport.IsSVPFrame())
        return;

    Timing timing(Pass::Water);
    FLOAT clear[4] = {0.f, 0.f, 0.f, 1.f};
    HW.pContext->ClearRenderTargetView(target.rt_ssfx_temp->pRT, clear);
    HW.pContext->ClearRenderTargetView(target.rt_ssfx_temp2->pRT, clear);
    target.u_setrt(target.rt_ssfx_temp, 0, 0, 0);

    const float width = float(RayLinkFsr::SceneWidth());
    const float height = float(RayLinkFsr::SceneHeight());
    target.set_viewport_size(HW.pContext, width / ps_ssfx_water.x, height / ps_ssfx_water.x);
    RCache.set_xform_world(Fidentity);
    auto& graph = RImplementation.GMBase;
    graph.r_dsgraph_render_water_ssr();
    target.set_viewport_size(HW.pContext, width, height);

    // Empty water leaves the source at its clear color. Clear history too,
    // so old reflections cannot survive a gap in visibility.
#ifdef RAYLINK_DX12
    if (graph.RGraph.mapWater.empty())
        HW.pContext->ClearRenderTargetView(target.rt_ssfx_water->pRT, clear);
    else
#endif
        HW.pContext->CopyResource(target.rt_ssfx_water->pTexture->surface_borrow(),
            target.rt_ssfx_temp->pTexture->surface_borrow());

    target.phase_ssfx_water_blur();
    target.phase_ssfx_water_waves();
}

inline void resolveScene(CRenderTarget& target)
{
    if (!RImplementation.o.dx10_msaa)
        return;

    HW.pContext->ResolveSubresource(target.rt_Generic_1->pTexture->surface_borrow(), 0,
        target.rt_Generic_1_r->pTexture->surface_borrow(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    HW.pContext->ResolveSubresource(target.rt_Generic_0->pTexture->surface_borrow(), 0,
        target.rt_Generic_0_r->pTexture->surface_borrow(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
}

inline void antialias(CRenderTarget& target)
{
    Timing timing(Pass::Antialias);
    if (!RayLinkFsr::Temporal() && ps_smaa_quality)
    {
        target.phase_smaa();
        RCache.set_Stencil(FALSE);
    }
    // The TAA history belongs to the main camera: the lens view neither blends with it nor writes it.
    if (!RayLinkFsr::Temporal() && RImplementation.o.ssfx_taa && ps_ssfx_taa.x > 0 && !coop::lens_view::drawing())
        target.phase_ssfx_taa();
}

inline void bindOutput(CRenderTarget& target, bool postprocess)
{
    if (postprocess)
        target.u_setrt(RImplementation.o.dx10_msaa ? target.rt_Generic : target.rt_Color, 0, 0, HW.pBaseZB);
    else
        target.u_setrt(RayLinkFsr::SceneWidth(), RayLinkFsr::SceneHeight(), HW.pBaseRT, nullptr, nullptr, HW.pBaseZB);
}

inline void hdr(CRenderTarget& target)
{
    if (!RImplementation.o.dx11_hdr10)
        return;

    // Each effect samples the preceding result, including bloom when both run.
    const auto copyColor = [&]()
    {
        HW.pContext->CopyResource(target.rt_Generic_0->pTexture->surface_borrow(),
            target.rt_Color->pTexture->surface_borrow());
    };
    if (ps_r4_hdr10_bloom_on)
    {
        copyColor();
        target.phase_hdr10_bloom();
    }
    if (ps_r4_hdr10_flare_on)
    {
        copyColor();
        target.phase_hdr10_lens_flare();
    }
}
}
