#pragma once
#include "QueueDraw.h"
#include "ScenePackets.h"

#ifdef RAYLINK_DX12
#include "FTreeVisual.h"
#include "../xrRenderDX12/QueueSort.h"
#include "../xrRenderDX12/CanopyPackets.inl"
#endif

namespace R_dsgraph
{
// Bindings and the recording interval belong to one nonempty pass, through clear.
template<class Draw>
void DrawPass(RenderQueue& queue, [[maybe_unused]] u32 pass, [[maybe_unused]] bool staticGeometry,
    bool clear, [[maybe_unused]] ShadowMode shadow, [[maybe_unused]] dx12::QueueSort* pending, Draw draw)
{
#ifdef RAYLINK_DX12
    const auto recording = dx12::QueueSort::Record(pending, queue, pass, staticGeometry);
    const dx12::TreePass trees(staticGeometry, clear, shadow);
#else
    SortPackets(queue);
#endif
    PacketBindings bindings;
    for (auto* cursor = queue.data(); cursor != queue.data() + queue.size(); ++cursor)
    {
        bindings.Apply(RCache, RImplementation, *cursor);
#ifdef RAYLINK_DX12
        if (trees.Draw(cursor, queue.data() + queue.size()))
            continue;
#endif
        draw(*cursor);
    }
    if (clear)
        queue.clear();
}
}
