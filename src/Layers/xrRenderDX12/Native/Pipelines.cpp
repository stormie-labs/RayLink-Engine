#include "Pipelines.h"
#include "../PipelineTimings.h"
#include "../OpaqueWork.h"
#include "../SunWork.h"
#include <unordered_set>

#include <wrl/client.h>
#include <cstring>
#include <new>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dx12::native
{
    using Microsoft::WRL::ComPtr;

    namespace
    {
        using Bytes = std::vector<BYTE>;

        // Lookup streams the same fields into a bucket hash and an exact comparison.
        // Only a cache miss materializes the key. Sampling avoids hashing entire shaders
        // on every draw. Equal prefixes still require a full byte comparison.
        struct Hash
        {
            size_t value = 0;

            void operator()(const void* data, size_t size)
            {
                constexpr size_t prefix = 64;
                const std::string_view sample(static_cast<const char*>(data), size < prefix ? size : prefix);
                value ^= std::hash<std::string_view>{}(sample) + 0x9e3779b9u + (value << 6) + (value >> 2);
            }
        };

        struct Match
        {
            const BYTE* cursor;
            size_t remaining;
            bool equal = true;

            void operator()(const void* data, size_t size)
            {
                if (!equal || size > remaining || std::memcmp(cursor, data, size) != 0)
                {
                    equal = false;
                    return;
                }
                cursor += size;
                remaining -= size;
            }
        };

        struct Save
        {
            Bytes bytes;

            void operator()(const void* data, size_t size)
            {
                const auto* begin = static_cast<const BYTE*>(data);
                bytes.insert(bytes.end(), begin, begin + size);
            }
        };

        template<class Sink, class... Fields>
        void Values(Sink& sink, Fields... fields)
        {
            const UINT words[] = { static_cast<UINT>(fields)... };
            sink(words, sizeof(words));
        }

        template<class Sink>
        bool Blob(Sink& sink, const void* data, size_t size)
        {
            sink(&size, sizeof(size));
            if (size == 0)
                return true;
            if (!data)
                return false;
            sink(data, size);
            return true;
        }

        template<class Sink>
        void Stencil(Sink& sink, const D3D12_DEPTH_STENCILOP_DESC& face)
        {
            Values(sink, face.StencilFailOp, face.StencilDepthFailOp, face.StencilPassOp, face.StencilFunc);
        }

        template<class Sink>
        bool Key(Sink& sink, const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc)
        {
            const auto& layout = desc.InputLayout;
            const auto& stream = desc.StreamOutput;
            if (desc.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT ||
                layout.NumElements > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT ||
                (layout.NumElements && !layout.pInputElementDescs) ||
                (stream.NumEntries && !stream.pSODeclaration) ||
                stream.NumStrides > D3D12_SO_BUFFER_SLOT_COUNT || (stream.NumStrides && !stream.pBufferStrides))
                return false;

            Values(sink, desc.NodeMask, desc.Flags, desc.SampleMask, desc.IBStripCutValue,
                desc.PrimitiveTopologyType, desc.SampleDesc.Count, desc.SampleDesc.Quality,
                desc.DSVFormat, desc.NumRenderTargets);
            for (UINT i = 0; i < desc.NumRenderTargets; ++i)
                Values(sink, desc.RTVFormats[i]);

            const auto& blend = desc.BlendState;
            Values(sink, blend.AlphaToCoverageEnable, blend.IndependentBlendEnable);
            for (const auto& rt : blend.RenderTarget)
            {
                Values(sink, rt.BlendEnable, rt.LogicOpEnable, rt.SrcBlend, rt.DestBlend, rt.BlendOp,
                    rt.SrcBlendAlpha, rt.DestBlendAlpha, rt.BlendOpAlpha, rt.LogicOp, rt.RenderTargetWriteMask);
            }
            const auto& raster = desc.RasterizerState;
            Values(sink, raster.FillMode, raster.CullMode, raster.FrontCounterClockwise, raster.DepthBias,
                raster.DepthClipEnable, raster.MultisampleEnable, raster.AntialiasedLineEnable,
                raster.ForcedSampleCount, raster.ConservativeRaster);
            sink(&raster.DepthBiasClamp, sizeof(raster.DepthBiasClamp));
            sink(&raster.SlopeScaledDepthBias, sizeof(raster.SlopeScaledDepthBias));

            const auto& depth = desc.DepthStencilState;
            Values(sink, depth.DepthEnable, depth.DepthWriteMask, depth.DepthFunc, depth.StencilEnable,
                depth.StencilReadMask, depth.StencilWriteMask);
            Stencil(sink, depth.FrontFace);
            Stencil(sink, depth.BackFace);

            Values(sink, layout.NumElements);
            for (UINT i = 0; i < layout.NumElements; ++i)
            {
                const auto& input = layout.pInputElementDescs[i];
                if (!input.SemanticName)
                    return false;
                Blob(sink, input.SemanticName, std::strlen(input.SemanticName));
                Values(sink, input.SemanticIndex, input.Format, input.InputSlot, input.AlignedByteOffset,
                    input.InputSlotClass, input.InstanceDataStepRate);
            }
            Values(sink, stream.NumEntries, stream.NumStrides, stream.RasterizedStream);
            for (UINT i = 0; i < stream.NumEntries; ++i)
            {
                const auto& output = stream.pSODeclaration[i];
                Values(sink, output.Stream, output.SemanticIndex, output.StartComponent, output.ComponentCount,
                    output.OutputSlot, output.SemanticName != nullptr);
                // A null semantic is a legal stream-output gap.
                if (output.SemanticName)
                    Blob(sink, output.SemanticName, std::strlen(output.SemanticName));
            }
            for (UINT i = 0; i < stream.NumStrides; ++i)
                Values(sink, stream.pBufferStrides[i]);

            for (const auto& shader : { desc.VS, desc.PS, desc.DS, desc.HS, desc.GS })
                if (!Blob(sink, shader.pShaderBytecode, shader.BytecodeLength))
                    return false;
            return Blob(sink, desc.CachedPSO.pCachedBlob, desc.CachedPSO.CachedBlobSizeInBytes);
        }

        template<class Sink>
        bool Key(Sink& sink, const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc)
        {
            Values(sink, desc.NodeMask, desc.Flags);
            return Blob(sink, desc.CS.pShaderBytecode, desc.CS.BytecodeLength) &&
                Blob(sink, desc.CachedPSO.pCachedBlob, desc.CachedPSO.CachedBlobSizeInBytes);
        }

        struct Entry
        {
            // The SDK exposes an immutable opaque signature. Retain it so a new
            // signature cannot reuse its identity while any entry references it.
            ComPtr<ID3D12RootSignature> root;
            Bytes key;
            ComPtr<ID3D12PipelineState> state;
        };

        using Table = std::unordered_multimap<size_t, Entry>;

        template<class Desc, class Create>
        HRESULT Lookup(Table& table, const Desc& desc, ID3D12PipelineState** out, bool compute, Create create)
        {
            Hash hash;
            auto& timing = pipeline_time::stats;
            pipeline_time::Timer lookup{timing.lookup};
            if (!Key(hash, desc))
            {
                if (pipeline_time::enabled)
                {
                    ++timing.invalid;
                    pipeline_time::ReportFailure(compute, "key", E_INVALIDARG);
                }
                return E_INVALIDARG;
            }
            const auto range = table.equal_range(hash.value);
            for (auto it = range.first; it != range.second; ++it)
            {
                const auto& entry = it->second;
                if (entry.root.Get() != desc.pRootSignature)
                    continue;
                Match match{ entry.key.data(), entry.key.size() };
                if (Key(match, desc) && match.equal && !match.remaining)
                {
                    if (pipeline_time::enabled) ++(compute ? timing.computeHits : timing.graphicsHits);
                    return entry.state.CopyTo(out);
                }
            }

            ComPtr<ID3D12PipelineState> state;
            const auto start = pipeline_time::Start();
            const HRESULT hr = compute ? create(&state) : opaque::Graphics([&] { return create(&state); });
            if (pipeline_time::enabled)
            {
                (compute ? timing.compute : timing.graphics).Add(start);
                if (FAILED(hr))
                {
                    ++timing.driverFailures;
                    timing.lastFailure = hr;
                    pipeline_time::ReportFailure(compute, "driver", hr);
                }
            }
            if (FAILED(hr))
                return hr;
            try
            {
                Save saved;
                Key(saved, desc);
                table.emplace(hash.value, Entry{ desc.pRootSignature, std::move(saved.bytes), state });
            }
            catch (const std::bad_alloc&)
            {
                return E_OUTOFMEMORY;
            }
            return state.CopyTo(out);
        }
    }

    struct Pipelines::Cache
    {
        ComPtr<ID3D12Device> device;
        Table graphics;
        Table compute;
        // The tables retain all identities until Initialize replaces this cache.
        using Drawn = std::unordered_set<ID3D12PipelineState*>;
        std::unique_ptr<Drawn> drawn;
    };

    void Pipelines::RecordDraw(ID3D12PipelineState* state, pipeline_time::Clock::time_point start)
    try
    {
        const auto end = pipeline_time::Clock::now();
        ++pipeline_time::stats.draws;
        if (!cache->drawn) cache->drawn = std::make_unique<Cache::Drawn>();
        if (cache->drawn->insert(state).second) pipeline_time::stats.firstDraw.Add(start, end);
    }
    catch (const std::bad_alloc&)
    {
        ++pipeline_time::stats.dropped;
    }

    Pipelines::Pipelines() = default;
    Pipelines::~Pipelines() = default;

    HRESULT Pipelines::Initialize(ID3D12Device* device)
    {
        if (!device)
            return E_INVALIDARG;
        try
        {
            auto fresh = std::make_unique<Cache>();
            fresh->device = device;
            cache = std::move(fresh);
            return S_OK;
        }
        catch (const std::bad_alloc&)
        {
            return E_OUTOFMEMORY;
        }
    }

    HRESULT Pipelines::Graphics(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** out)
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (!cache)
            return E_UNEXPECTED;
        return Lookup(cache->graphics, desc, out, false, [&](ID3D12PipelineState** state)
        {
            sun_work::Span creation(sun_work::farGraphics);
            return cache->device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(state));
        });
    }

    HRESULT Pipelines::Compute(const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** out)
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (!cache)
            return E_UNEXPECTED;
        return Lookup(cache->compute, desc, out, true, [&](ID3D12PipelineState** state)
        {
            return cache->device->CreateComputePipelineState(&desc, IID_PPV_ARGS(state));
        });
    }
}
