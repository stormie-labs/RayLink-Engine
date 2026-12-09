// Included from FTreeVisual.cpp after the shared drawTreeInstances helper.
R_constant* FTreeVisual_ST::ShadowRows()
{
    const auto& tree = RCache.tree;
    if (RCache.LOD.c_LOD || tree.c_m_xform_v || tree.c_c_scale || tree.c_c_bias || tree.c_c_sun)
        return nullptr;
    auto vertexOnly = [](const R_constant* c) {
        return c && (c->destination & ~RC_dest_vertex_cb_index_mask) == RC_dest_vertex;
    };
    if (!vertexOnly(tree.c_m_xform) || tree.c_m_xform->vs.cls != RC_3x4)
        return nullptr;
    auto* rows = RCache.get_c(RImplementation.Target->lighting.treeShadowRows);
    return vertexOnly(rows) && dx12::GrassArray(rows).Count() == 3 * (dx12::TreeShadowLimit - 1) ? rows : nullptr;
}

bool FTreeVisual_ST::RenderShadowBatch(FTreeVisual_ST* const* trees, u32 count, R_constant* rows)
{
    VERIFY(count > 1 && count <= dx12::TreeShadowLimit);
    auto* extra = dx12::GrassArray(rows).Map(3 * (count - 1));
    if (!extra)
        return false;
    for (u32 i = 1; i < count; ++i)
        dx12::TreeRows(extra + 3 * (i - 1), trees[i]->xform);
    drawTreeInstances(trees[0], count);
    return true;
}
