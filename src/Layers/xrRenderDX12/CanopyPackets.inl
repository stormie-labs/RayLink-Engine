#include "CanopyBatch.h"
#include "../xrRender/ShadowMode.h"
#include "TreeShadowBatch.h"
#include <tuple>
#include "ComparisonSwitch.h"
#include "Device.h"
#include "../xrRenderPC_R4/CanopyShader.h"

namespace dx12
{
using R_dsgraph::RenderPacket;
using R_dsgraph::ShadowMode;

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

static void drawShadowBatch(RenderPacket* batch, unsigned count, R_constant* rows, ShadowMode mode)
{
    if (count > 1)
    {
        FTreeVisual_ST* trees[TreeShadowLimit];
        for (unsigned i = 0; i < count; ++i)
            trees[i] = static_cast<FTreeVisual_ST*>(batch[i].item.pVisual);
        if (FTreeVisual_ST::RenderShadowBatch(trees, count, rows))
        {
            if (mode == ShadowMode::Sun) RecordTreeShadowDraw(count);
            return;
        }
    }

    // A single tree needs no instance upload. A failed upload must replay
    // the whole run in the same order, including for retained local queues.
    for (unsigned i = 0; i < count; ++i)
    {
        static_cast<FTreeVisual_ST*>(batch[i].item.pVisual)->Render(0.f);
        if (mode == ShadowMode::Sun) RecordTreeShadowDraw(1);
    }
}

static RenderPacket* renderShadowTrees(RenderPacket* first, RenderPacket* end, ShadowMode mode)
{
    auto tree = [](const RenderPacket& p) { return p.item.pVisual->Type == MT_TREE_ST; };
    if (!tree(*first) || first->pGS || first->pHS || first->pDS || !first->pState)
        return first;

    // Local lights retain the sorted queue. Only adjacent instances with
    // identical full bindings and mesh ranges can share a draw in that order.
    static_assert(CanopyLimit <= TreeShadowLimit);
    const unsigned adjacent = mode == ShadowMode::Local ? CanopyRun(first, end, tree, treeMesh) : 0;
    if (mode == ShadowMode::Local && adjacent < 2)
        return first;

    auto* rows = FTreeVisual_ST::ShadowRows();
    if (!rows || !first->pState->WritesOnlyDepth())
        return first;
    const auto draw = [rows, mode](RenderPacket* batch, unsigned count) {
        drawShadowBatch(batch, count, rows, mode);
    };
    if (mode == ShadowMode::Sun)
        return GroupTreeShadows(first, end, tree, treeMesh, draw);
    draw(first, adjacent);
    return first + adjacent;
}

// A consuming batch advances to its last packet. On a miss the caller draws
// the current packet normally, with the same bindings already applied.
class TreePass
{
    ShadowMode shadow = ShadowMode::None;
    bool canopy = false;

    static bool localEnabled()
    {
        static const bool enabled = [] {
            char flag[2]{};
            return GetEnvironmentVariableA("RAYLINK_DX12_LOCAL_TREES", flag, sizeof(flag)) == 1 && flag[0] == '1';
        }();
        return enabled;
    }

public:
    TreePass(bool staticGeometry, bool clear, ShadowMode requested)
    {
        if (!staticGeometry) return;
        if (requested == ShadowMode::Sun && clear)
            shadow = requested;
        else if (requested == ShadowMode::Local && !clear &&
            RImplementation.phase == CRender::PHASE_SMAP && localEnabled())
            shadow = requested;
        else if (requested == ShadowMode::None && clear && RImplementation.phase == CRender::PHASE_NORMAL)
            canopy = CanopyEnabled() && !compare::Disabled(compare::Canopy);
    }

    bool Draw(RenderPacket*& cursor, RenderPacket* end) const
    {
        if (shadow == ShadowMode::None && !canopy) return false;
        auto* next = canopy ? cursor + renderCanopy(cursor, end) : renderShadowTrees(cursor, end, shadow);
        if (next == cursor) return false;
        cursor = next - 1;
        return true;
    }
};
}
