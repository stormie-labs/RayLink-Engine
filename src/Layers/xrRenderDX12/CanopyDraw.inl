// Included from FTreeVisual.cpp after the engine tree setup definitions.
#include "CanopyBatch.h"

// Instance zero keeps the ordinary transform and all shared wind inputs.
static void drawTreeInstances(FTreeVisual_ST* first, unsigned count)
{
    first->FTreeVisual::Render(0.f);
    RCache.set_Geometry(first->rm_geom);
    RCache.Render(D3DPT_TRIANGLELIST, first->vBase, 0, first->vCount, first->iBase, first->dwPrimitives, count);
    RCache.stat.r.s_flora.add(first->vCount * count);
}

bool FTreeVisual_ST::RenderCanopy(FTreeVisual_ST* const* trees, unsigned count)
{
    const auto vertexOnly = [](const R_constant* c) {
        return c && c->type == RC_float &&
            (c->destination & ~RC_dest_vertex_cb_index_mask) == RC_dest_vertex;
    };
    const auto& tree = RCache.tree;
    if (count < 2 || count > dx12::CanopyLimit || RCache.LOD.c_LOD ||
        !vertexOnly(tree.c_m_xform) || tree.c_m_xform->vs.cls != RC_3x4 ||
        !vertexOnly(tree.c_m_xform_v) || tree.c_m_xform_v->vs.cls != RC_3x4)
        return false;
    for (auto* c : {tree.c_c_scale, tree.c_c_bias})
        if (c && (!vertexOnly(c) || c->vs.cls != RC_1x4))
            return false;

    const auto* sunSlot = tree.c_c_sun;
    if (sunSlot && (!vertexOnly(sunSlot) || (sunSlot->vs.cls != RC_1x2 && sunSlot->vs.cls != RC_1x4)))
        return false;

    static shared_str name("rl_canopy_rows");
    auto* constant = RCache.get_c(name);
    if (!vertexOnly(constant))
        return false;
    dx12::GrassArray rows(constant);
    if (rows.Count() != dx12::CanopyRows * (dx12::CanopyLimit - 1))
        return false;
    auto* dst = rows.Map(dx12::CanopyRows * (count - 1));
    if (!dst)
        return false;

    const float s = ps_r__Tree_SBC * 1.3333f;
    for (unsigned i = 1; i < count; ++i, dst += dx12::CanopyRows)
    {
        auto& t = *trees[i];
        Fmatrix view;
        view.mul_43(RCache.get_xform_view(), t.xform);
        dx12::TreeRows(dst, t.xform);
        dx12::TreeRows(dst + 3, view);
        const auto& a = t.c_scale;
        const auto& b = t.c_bias;
        dst[6].set(s * a.rgb.x, s * a.rgb.y, s * a.rgb.z, s * a.hemi);
        dst[7].set(s * b.rgb.x, s * b.rgb.y, s * b.rgb.z, s * b.hemi);
        dst[8].set(s * a.sun, s * b.sun, 0, 0);
    }
    drawTreeInstances(trees[0], count);
    dx12::RecordCanopyDraw(count);
    return true;
}
