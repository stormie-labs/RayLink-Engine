#include "CanopyBatch.h"
#include "../xrRenderPC_R4/CanopyShader.h"

static auto treeMesh(const RenderPacket& p)
{
    const auto* v = static_cast<FTreeVisual_ST*>(p.item.pVisual);
    return std::make_tuple(reinterpret_cast<size_t>(v->rm_geom._get()), v->vBase, v->vCount, v->iBase, v->dwPrimitives);
}

static unsigned renderCanopy(RenderPacket* first, RenderPacket* end)
{
    const auto n = dx12::CanopyRun(first, end,
        [](const RenderPacket& p) { return p.item.pVisual->Type == MT_TREE_ST; }, treeMesh);
    if (n < 2)
        return 0;
    FTreeVisual_ST* trees[dx12::CanopyLimit];
    for (unsigned i = 0; i < n; ++i)
        trees[i] = static_cast<FTreeVisual_ST*>(first[i].item.pVisual);
    return FTreeVisual_ST::RenderCanopy(trees, n) ? n : 0;
}
