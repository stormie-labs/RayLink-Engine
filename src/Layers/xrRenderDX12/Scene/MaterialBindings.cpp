#include "ContextState.h"
#include <algorithm>
#include <tuple>

namespace dx12::scene
{
#define BIND_TRY(expr) do { const HRESULT result_ = (expr); if (FAILED(result_)) return Trace(result_, #expr); } while (false)
namespace
{
// Resolve each upload once, even on a miss. Invalidate before changing cached
// views so a failed upload or a heap rollover cannot leave a stale table hit.
HRESULT prepareConstants(Recorder& rec, UINT64 openBatch, Stage& stage, const native::StageTable& table)
{
    if (table.slots.size() > stage.constants.size()) return E_INVALIDARG;
    // A cached layout is immutable and all its slots passed validation when
    // the table was built. Buffer contents can still change independently.
    const bool validated = stage.constantLayout == &table;
    if (!validated) stage.constantLayout = nullptr;
    UINT ordinal = 0;
    for (const auto& slot : table.slots)
    {
        if (!validated && (slot.type != D3D12_DESCRIPTOR_RANGE_TYPE_CBV ||
            slot.space || slot.index >= stage.constants.size()))
            return E_INVALIDARG;
        D3D12_CONSTANT_BUFFER_VIEW_DESC view{};
        if (auto* buffer = stage.constants[slot.index].Get(); buffer && !buffer->RecordedConstant(openBatch, view))
        {
            const HRESULT hr = buffer->ConstantView(rec, view);
            if (FAILED(hr)) return hr;
        }
        auto& previous = stage.constantViews[ordinal++];
        if (view.BufferLocation == previous.BufferLocation && view.SizeInBytes == previous.SizeInBytes) continue;
        stage.constantLayout = nullptr;
        previous = view;
    }
    return S_OK;
}

HRESULT nullImage(ID3D12Device* device, const native::Register& slot, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    const auto dimension = slot.dimension == D3D_SRV_DIMENSION_BUFFEREX ? D3D_SRV_DIMENSION_BUFFER : slot.dimension;
    view.Format = slot.returnType == D3D_RETURN_TYPE_UINT ? DXGI_FORMAT_R8G8B8A8_UINT :
        slot.returnType == D3D_RETURN_TYPE_SINT ? DXGI_FORMAT_R8G8B8A8_SINT : DXGI_FORMAT_R8G8B8A8_UNORM;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.ViewDimension = static_cast<D3D12_SRV_DIMENSION>(dimension);
    switch (dimension)
    {
    case D3D_SRV_DIMENSION_BUFFER:
        view.Buffer.NumElements = 1;
        if (slot.input == D3D_SIT_BYTEADDRESS)
        {
            view.Format = DXGI_FORMAT_R32_TYPELESS;
            view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        }
        else if (slot.input == D3D_SIT_STRUCTURED)
        {
            view.Format = DXGI_FORMAT_UNKNOWN;
            view.Buffer.StructureByteStride = slot.structureStride;
        }
        break;
    case D3D_SRV_DIMENSION_TEXTURE1D: view.Texture1D.MipLevels = 1; break;
    case D3D_SRV_DIMENSION_TEXTURE1DARRAY: view.Texture1DArray.MipLevels = view.Texture1DArray.ArraySize = 1; break;
    case D3D_SRV_DIMENSION_TEXTURE2D: view.Texture2D.MipLevels = 1; break;
    case D3D_SRV_DIMENSION_TEXTURE2DARRAY: view.Texture2DArray.MipLevels = view.Texture2DArray.ArraySize = 1; break;
    case D3D_SRV_DIMENSION_TEXTURE2DMS: break;
    case D3D_SRV_DIMENSION_TEXTURE2DMSARRAY: view.Texture2DMSArray.ArraySize = 1; break;
    case D3D_SRV_DIMENSION_TEXTURE3D: view.Texture3D.MipLevels = 1; break;
    case D3D_SRV_DIMENSION_TEXTURECUBE: view.TextureCube.MipLevels = 1; break;
    case D3D_SRV_DIMENSION_TEXTURECUBEARRAY: view.TextureCubeArray.MipLevels = view.TextureCubeArray.NumCubes = 1; break;
    default: return E_INVALIDARG;
    }
    device->CreateShaderResourceView(nullptr, &view, handle);
    return S_OK;
}
}

HRESULT Context::State::NullImage(size_t ordinal, const native::Register& slot, D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    return nullImages[ordinal].Ensure(slot, [&] { return nullImage(rec.Device(), slot, handle); });
}

// Only pure SRV tables reach this path. A pinned lease identifies the exact
// view, including its device, format and range, even after the caller releases it.
// Invalidate before changing a slot so a failed refresh cannot hit the old table.
HRESULT Context::State::RefreshResources(Stage& stage, const native::StageTable& table, const DepthStencilView* depth)
{
    static const bool checkRecorded = [] {
        char flag[2]{};
        return !(GetEnvironmentVariableA("RAYLINK_DX12_NO_SRV_REUSE", flag, 2) == 1 && flag[0] == '1');
    }();
    auto* depthBacking = checkRecorded && depth ? depth->Target()->Native() : nullptr;
    bool missing = false;
    UINT ordinal = 0;
    for (const auto& slot : table.slots)
    {
        auto& handle = stage.resourceViews[ordinal];
        auto& previous = stage.resourceLeases[ordinal++];
        auto* image = stage.images[slot.index].Get();
        if (!image)
        {
            missing = true;
            if (previous) stage.resourceLayout = nullptr;
            previous = nullptr;
            continue;
        }
        auto* target = image->Target();
        D3D11_RESOURCE_DIMENSION dimension{};
        target->GetType(&dimension);
        const auto* surface = checkRecorded && dimension != D3D11_RESOURCE_DIMENSION_BUFFER
            ? &static_cast<Image*>(target)->Surface() : nullptr;
        auto* backing = surface ? surface->Get() : target->Native();
        const bool same = previous && image->LeaseFor(backing) == previous;
        // Aliased depth needs the full plane and read-only checks.
        if (same && surface && backing != depthBacking &&
            surface->RecordedIn(rec.Frames(), D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE))
            continue;
        if (!same && !PatchImages()) return S_FALSE;
        BIND_TRY(image->Transition(rec, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE, depth));
        if (!same)
        {
            stage.resourceLayout = nullptr;
            BIND_TRY(image->Handle(rec, &handle));
            previous = image->LeaseFor(backing);
        }
    }
    if (stage.resourceLayout) return S_OK;
    // Another table may have requested a different null view at the same ordinal.
    if (missing)
    {
        auto temp = scratchStart;
        for (UINT i = 0; i < ordinal; ++i, temp.ptr += stride)
        {
            if (stage.resourceLeases[i]) continue;
            BIND_TRY(NullImage(i, table.slots[i], temp));
            stage.resourceViews[i] = temp;
        }
    }
    BIND_TRY(rec.Bindings().Table(table.heap, stage.resourceViews, ordinal, &stage.resourceTable));
    stage.resourceLayout = &table;
    return S_OK;
}

HRESULT Context::State::Bind(const Material& material, bool observeReuse)
{
    const auto& layout = material.layout;
    bool reused = false;
    if (generation != rec.BindingGeneration())
    {
        generation = rec.BindingGeneration();
        for (auto& stage : current.stages) stage.constantLayout = stage.resourceLayout = stage.samplerLayout = nullptr;
        samplerTables.clear();
        retainedSamplers.clear();
    }

    auto* list = rec.List();
    tables.resize(layout.Tables().size());
    const auto* keys = shareTables && !material.keys.empty() ? material.keys.data() : nullptr;
    for (UINT i = 0; i < tables.size(); ++i)
    {
        const auto& table = keys ? *keys[i] : layout.Tables()[i];
        if (table.slots.empty() || table.slots.size() > nullImages.size()) return E_INVALIDARG;
        auto& stage = current.stages[table.stage];
        if (stage.samplerLayout == &table)
        {
            reused = true;
            tables[i] = stage.samplerTable;
            continue;
        }
        const bool constants = table.slots.front().type == D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
        if (constants)
        {
            BIND_TRY(prepareConstants(rec, list ? rec.Generation() : 0, stage, table));
            if (table.directBytes)
            {
                // Root arguments are identified by signature and index. Keep
                // the address in the same 64-bit change tracker as table handles.
                const auto& view = stage.constantViews[0];
                if (!view.BufferLocation || view.SizeInBytes < table.directBytes) return E_INVALIDARG;
                tables[i].ptr = view.BufferLocation;
                continue;
            }
            if (stage.constantLayout != &table)
            {
                const UINT count = static_cast<UINT>(table.slots.size());
                BIND_TRY(rec.Bindings().ConstantTable(stage.constantViews, count, &tables[i]));
                stage.constantLayout = &table;
                stage.constantTable = tables[i];
            }
            else
            {
                reused = true;
                tables[i] = stage.constantTable;
            }
            continue;
        }
        if (stage.resourceLayout == &table)
        {
            const auto previous = stage.resourceTable.ptr;
            const HRESULT reuse = RefreshResources(stage, table, layout.IsCompute() ? nullptr : current.depth.Get());
            BIND_TRY(reuse);
            if (reuse == S_OK)
            {
                if (previous == stage.resourceTable.ptr) reused = true;
                if (stage.changedImages) compare::Observe(compare::Images);
                stage.changedImages = false;
                tables[i] = stage.resourceTable;
                continue;
            }
        }
        bool reusable = table.heap == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV &&
            table.slots.size() <= ARRAYSIZE(stage.resourceViews);
        if (reusable)
        {
            stage.resourceLayout = nullptr;
            stage.changedImages = false;
        }
        auto temp = scratchStart;
        handles.clear();
        samplerKey.clear();
        for (const auto& slot : table.slots)
        {
            if (slot.space) return E_INVALIDARG;
            auto handle = temp;
            temp.ptr += stride;
            const UINT index = slot.index;
            switch (slot.type)
            {
            case D3D12_DESCRIPTOR_RANGE_TYPE_SRV:
            {
                if (index >= stage.images.size()) return E_INVALIDARG;
                auto* image = stage.images[index].Get();
                if (!image)
                {
                    if (reusable) stage.resourceLeases[handles.size()] = nullptr;
                    BIND_TRY(NullImage(handles.size(), slot, handle));
                    break;
                }
                BIND_TRY(image->Transition(rec, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE,
                    layout.IsCompute() ? nullptr : current.depth.Get()));
                BIND_TRY(image->Handle(rec, &handle));
                if (reusable)
                {
                    stage.resourceViews[handles.size()] = handle;
                    stage.resourceLeases[handles.size()] = image->LeaseFor(image->Target()->Native());
                }
                break;
            }
            case D3D12_DESCRIPTOR_RANGE_TYPE_UAV:
            {
                if (index >= current.writes.size() || !current.writes[index]) return E_INVALIDARG;
                reusable = false;
                auto& view = current.writes[index];
                BIND_TRY(view->Transition(rec, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
                BIND_TRY(view->Handle(rec, &handle));
                break;
            }
            case D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER:
            {
                if (index >= stage.samplers.size()) return E_INVALIDARG;
                auto& sampler = stage.samplers[index] ? stage.samplers[index] : defaultSampler;
                BIND_TRY(sampler->Handle(rec, &handle));
                samplerKey.push_back(handle.ptr);
                break;
            }
            default: return E_INVALIDARG;
            }
            handles.push_back(handle);
        }
        if (!samplerKey.empty())
        {
            const auto found = samplerTables.find(samplerKey);
            if (found != samplerTables.end())
            {
                stage.samplerLayout = &table;
                tables[i] = stage.samplerTable = found->second;
                continue;
            }
        }
        BIND_TRY(rec.Bindings().Table(table.heap, handles.data(), static_cast<UINT>(handles.size()), &tables[i]));
        if (reusable)
        {
            stage.resourceLayout = &table;
            stage.resourceTable = tables[i];
        }
        if (!samplerKey.empty())
        {
            // Prevent CPU descriptor reuse under an existing key during this recording.
            for (const auto& slot : table.slots)
                if (stage.samplers[slot.index]) retainedSamplers.push_back(stage.samplers[slot.index]);
            samplerTables.emplace(samplerKey, tables[i]);
            stage.samplerLayout = &table;
            stage.samplerTable = tables[i];
        }
    }
    auto& bound = rec.GraphicsForDraw();
    if (bound.boundHeaps != generation)
    {
        BIND_TRY(rec.Bindings().Bind(list));
        bound.validTables = 0;
        bound.boundHeaps = generation;
    }
    for (UINT i = 0; i < tables.size(); ++i)
    {
        if (layout.IsCompute()) list->SetComputeRootDescriptorTable(i, tables[i]);
        else if (bound.TableChanged(i, tables[i]))
        {
            if (layout.Tables()[i].directBytes)
                list->SetGraphicsRootConstantBufferView(i, tables[i].ptr);
            else
                list->SetGraphicsRootDescriptorTable(i, tables[i]);
        }
    }
    if (observeReuse && reused) compare::Observe(compare::Draw);
    return S_OK;
}

// A root index belongs to the signature. Descriptor storage depends on the
// ordered registers, including the metadata used to create typed nulls.
bool Context::State::TableLess::operator()(const native::StageTable* a, const native::StageTable* b) const
{
    const auto header = [](const native::StageTable& t) { return std::tie(t.stage, t.heap, t.directBytes); };
    if (header(*a) != header(*b)) return header(*a) < header(*b);
    const auto fields = [](const native::Register& r) {
        return std::tie(r.type, r.index, r.space, r.dimension, r.input, r.returnType, r.structureStride);
    };
    return std::lexicographical_compare(a->slots.begin(), a->slots.end(), b->slots.begin(), b->slots.end(),
        [&](const auto& x, const auto& y) { return fields(x) < fields(y); });
}

// Use one stable description per distinct register sequence. Its address
// identifies compatible tables directly in Bind, independent of root index.
// Keep checking addresses, leases, transitions and heap generation there.
bool Context::State::ShareTablesFor(Material& material)
{
    const auto& descriptions = material.layout.Tables();
    auto& keys = material.keys;
    if (keys.size() != descriptions.size())
    {
        keys.reserve(descriptions.size());
        while (keys.size() < descriptions.size())
            keys.push_back(*tableKeys.insert(&descriptions[keys.size()]).first);
    }
    if (ReuseDraw()) return true;
    // The comparison can switch modes between draws on the same list. Drop
    // graphics hits on each material change while sharing is disabled.
    for (UINT i = 1; i < ARRAYSIZE(current.stages); ++i)
    {
        auto& stage = current.stages[i];
        stage.constantLayout = stage.resourceLayout = stage.samplerLayout = nullptr;
    }
    return false;
}
#undef BIND_TRY
}
