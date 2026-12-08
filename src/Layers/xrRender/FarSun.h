#pragma once
#include "FarSunView.h"
#include "../xrRenderDX12/Scene/Context.h"
#include <dxgi1_4.h>
#include <algorithm>

namespace sun
{
// Owned by the render target. Only the depth survives other cascades and
// local lights. Lighting, the middle boundary and derived min/max stay current.
class FarSun
{
    using Context = dx12::scene::Context;
    using Image = dx12::scene::Image;
    Microsoft::WRL::ComPtr<Image> depth;
    Microsoft::WRL::ComPtr<ID3D12Resource> source;
    Microsoft::WRL::ComPtr<dx12::scene::Query> event;
    FarSunCadence cadence;
    Fmatrix transform{};
    bool ready{}, canSave{};
    unsigned lastUse{};
    std::uint64_t checkBudgetAt{}, retryAt{};

    bool budget(Context& context, Image& map, IDXGIAdapter* adapter) const
    {
        Microsoft::WRL::ComPtr<IDXGIAdapter3> memory;
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (!adapter || FAILED(adapter->QueryInterface(IID_PPV_ARGS(&memory))) ||
            FAILED(memory->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) ||
            info.CurrentUsage >= info.Budget) return false;
        const auto& desc = map.Surface().Description();
        const UINT64 bytes = depth ? 0 : context.Recording().Device()->GetResourceAllocationInfo(0,1,&desc).SizeInBytes;
        const UINT64 freeBytes = info.Budget - info.CurrentUsage;
        // Leave room for transient allocations. Under pressure, release the
        // optional copy and back off instead of retrying allocation every frame.
        return bytes <= freeBytes && freeBytes-bytes >= (std::max)(UINT64(64) << 20, info.Budget / 16);
    }

    bool unavailable(std::uint64_t ms)
    {
        ++failures;
        depth.Reset();
        event.Reset();
        source.Reset();
        retryAt = ms + 5000;
        return false;
    }

public:
    unsigned frames{}, saved{}, reused{}, failures{};

    void expire(unsigned frame)
    {
        // This also runs when no sun pass is scheduled, e.g. at night.
        if (!depth || frame-lastUse < 120) return;
        depth.Reset();
        event.Reset();
        source.Reset();
        ready = canSave = false;
        cadence = {};
    }

    bool restore(Context& context, Image* map, const FarSunView& view, Fmatrix& current)
    {
        ++frames;
        const bool available = ready;
        ready = false; // Consume even on rejection. A restored frame never seeds another.
        canSave = cadence.observe(view);
        if (!available || !canSave || !map || map->Native() != source.Get() ||
            !validFarTransform(current) || FAILED(context.Status())) return false;

        // S_FALSE means queued or still recording. The copy runs later on the
        // same direct queue. A discarded list reports failure through the event.
        if (FAILED(context.GetData(event.Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH)) ||
            FAILED(context.CopyResource(map, depth.Get())))
        {
            ++failures;
            return false;
        }
        current = transform;
        canSave = false;
        lastUse = view.frame;
        ++reused;
        return true;
    }

    bool save(Context& context, Image* map, IDXGIAdapter* adapter, const FarSunView& view, const Fmatrix& current)
    {
        ready = false;
        if (!canSave || !map || !map->Native() || !view.valid() || !validFarTransform(current) ||
            FAILED(context.Status()) || view.ms < retryAt) return false;
        if (source.Get() != map->Native())
        {
            depth.Reset();
            event.Reset();
        }
        if (!depth || view.ms >= checkBudgetAt)
        {
            if (!budget(context,*map,adapter)) return unavailable(view.ms);
            checkBudgetAt = view.ms + 2000;
        }
        if (!depth)
        {
            D3D11_TEXTURE2D_DESC desc{};
            map->GetDesc(&desc);
            const D3D11_QUERY_DESC marker{D3D11_QUERY_EVENT,0};
            if (desc.Width != view.resolution || desc.Height != view.resolution || desc.SampleDesc.Count != 1 ||
                desc.MipLevels != 1 || desc.ArraySize != 1 || !(desc.BindFlags & D3D11_BIND_DEPTH_STENCIL) ||
                FAILED(context.CreateTexture2D(&desc,nullptr,&depth)) ||
                FAILED(context.CreateQuery(&marker,&event))) return unavailable(view.ms);
            source = map->Native();
        }
        if (FAILED(context.CopyResource(depth.Get(),map)) || FAILED(context.End(event.Get())))
            return unavailable(view.ms);
        lastUse = view.frame;
        transform = current;
        ready = true;
        ++saved;
        return true;
    }
};
}
