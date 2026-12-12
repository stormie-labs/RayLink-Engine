#include "Pipelines.h"
#include "Linkage.h"
#include "PipelineDisk.h"
#include "../PipelineTimings.h"
#include "../OpaqueWork.h"
#include "../SunWork.h"

#include <wrl/client.h>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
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

        // The key format read back: a stored description is rebuilt from it. shape is the length before the stage
        // blobs. With whole, the stage and cached blobs follow and their spans point into the key bytes.
        struct Described
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics{};
            D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};
            std::vector<D3D12_INPUT_ELEMENT_DESC> inputs;
            std::vector<D3D12_SO_DECLARATION_ENTRY> outputs;
            std::vector<UINT> strides;
            std::deque<std::string> names;
            size_t shape{};
            disk::Span stages[disk::kMaxStages]{};
            disk::Span cached{};
        };

        struct Reader
        {
            const BYTE* at;
            const BYTE* end;
            bool ok = true;

            bool Take(void* out, size_t size)
            {
                if (!ok || size_t(end - at) < size)
                    return ok = false;
                std::memcpy(out, at, size);
                at += size;
                return true;
            }

            template<class T>
            void operator()(T& field)
            {
                UINT word{};
                if (Take(&word, sizeof(word)))
                    field = static_cast<T>(word);
            }

            void operator()(float& field) { Take(&field, sizeof(field)); }

            bool Blob(disk::Span& span)
            {
                size_t size{};
                if (!Take(&size, sizeof(size)) || size_t(end - at) < size)
                    return ok = false;
                span = { size ? at : nullptr, size };
                at += size;
                return true;
            }

            const char* Name(std::deque<std::string>& names)
            {
                disk::Span text;
                if (!Blob(text) || !text.size || std::memchr(text.data, 0, text.size))
                {
                    ok = false;
                    return nullptr;
                }
                names.emplace_back(reinterpret_cast<const char*>(text.data), text.size);
                return names.back().c_str();
            }
        };

        template<class... Fields>
        void Read(Reader& r, Fields&... fields) { (r(fields), ...); }

        bool Decode(const BYTE* data, size_t size, bool compute, bool whole, Described& out)
        {
            Reader r{ data, data + size };
            if (compute)
            {
                auto& d = out.compute;
                Read(r, d.NodeMask, d.Flags);
                out.shape = size_t(r.at - data);
                if (whole && r.Blob(out.stages[0]))
                    d.CS = { out.stages[0].data, out.stages[0].size };
            }
            else
            {
                auto& d = out.graphics;
                Read(r, d.NodeMask, d.Flags, d.SampleMask, d.IBStripCutValue, d.PrimitiveTopologyType,
                    d.SampleDesc.Count, d.SampleDesc.Quality, d.DSVFormat, d.NumRenderTargets);
                if (d.NumRenderTargets > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT)
                    return false;
                for (UINT i = 0; i < d.NumRenderTargets; ++i)
                    r(d.RTVFormats[i]);
                auto& blend = d.BlendState;
                Read(r, blend.AlphaToCoverageEnable, blend.IndependentBlendEnable);
                for (auto& rt : blend.RenderTarget)
                    Read(r, rt.BlendEnable, rt.LogicOpEnable, rt.SrcBlend, rt.DestBlend, rt.BlendOp,
                        rt.SrcBlendAlpha, rt.DestBlendAlpha, rt.BlendOpAlpha, rt.LogicOp, rt.RenderTargetWriteMask);
                auto& raster = d.RasterizerState;
                Read(r, raster.FillMode, raster.CullMode, raster.FrontCounterClockwise, raster.DepthBias,
                    raster.DepthClipEnable, raster.MultisampleEnable, raster.AntialiasedLineEnable,
                    raster.ForcedSampleCount, raster.ConservativeRaster, raster.DepthBiasClamp, raster.SlopeScaledDepthBias);
                auto& depth = d.DepthStencilState;
                Read(r, depth.DepthEnable, depth.DepthWriteMask, depth.DepthFunc, depth.StencilEnable,
                    depth.StencilReadMask, depth.StencilWriteMask);
                for (auto* face : { &depth.FrontFace, &depth.BackFace })
                    Read(r, face->StencilFailOp, face->StencilDepthFailOp, face->StencilPassOp, face->StencilFunc);

                UINT elements{};
                r(elements);
                if (elements > D3D12_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT)
                    return false;
                out.inputs.resize(elements);
                for (auto& input : out.inputs)
                {
                    input.SemanticName = r.Name(out.names);
                    Read(r, input.SemanticIndex, input.Format, input.InputSlot, input.AlignedByteOffset,
                        input.InputSlotClass, input.InstanceDataStepRate);
                }
                auto& stream = d.StreamOutput;
                Read(r, stream.NumEntries, stream.NumStrides, stream.RasterizedStream);
                if (stream.NumEntries > D3D12_SO_STREAM_COUNT * D3D12_SO_OUTPUT_COMPONENT_COUNT ||
                    stream.NumStrides > D3D12_SO_BUFFER_SLOT_COUNT)
                    return false;
                out.outputs.resize(stream.NumEntries);
                for (auto& output : out.outputs)
                {
                    UINT named{};
                    Read(r, output.Stream, output.SemanticIndex, output.StartComponent, output.ComponentCount,
                        output.OutputSlot, named);
                    output.SemanticName = named ? r.Name(out.names) : nullptr;
                }
                out.strides.resize(stream.NumStrides);
                for (auto& stride : out.strides)
                    r(stride);
                out.shape = size_t(r.at - data);
                d.InputLayout = { out.inputs.empty() ? nullptr : out.inputs.data(), elements };
                stream.pSODeclaration = out.outputs.empty() ? nullptr : out.outputs.data();
                stream.pBufferStrides = out.strides.empty() ? nullptr : out.strides.data();
                if (whole)
                {
                    for (auto& stage : out.stages)
                        r.Blob(stage);
                    const auto code = [](const disk::Span& s) { return D3D12_SHADER_BYTECODE{ s.data, s.size }; };
                    d.VS = code(out.stages[0]);
                    d.PS = code(out.stages[1]);
                    d.DS = code(out.stages[2]);
                    d.HS = code(out.stages[3]);
                    d.GS = code(out.stages[4]);
                }
            }
            if (whole)
                r.Blob(out.cached);
            return r.ok && r.at == r.end;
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

        template<class Desc>
        Table::iterator Find(Table& table, size_t hash, const Desc& desc)
        {
            const auto range = table.equal_range(hash);
            for (auto it = range.first; it != range.second; ++it)
            {
                const auto& entry = it->second;
                if (entry.root.Get() != desc.pRootSignature)
                    continue;
                Match match{ entry.key.data(), entry.key.size() };
                if (Key(match, desc) && match.equal && !match.remaining)
                    return it;
            }
            return table.end();
        }

        // A first use by the frame, for the store: a pipeline it created, or one the worker created ahead that it
        // claimed. The entry lives in the frame's table, whose nodes keep their address until the cache ends, and is
        // never changed after insertion, so the worker reads it without a lock.
        struct Use
        {
            disk::Kind kind;
            const Entry* entry;
            bool created;
        };

        // Above this many unprocessed uses the frame stops queueing: the store is behind or failing.
        constexpr size_t kMaxQueued = 4096;

        bool Lost(HRESULT hr)
        {
            return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG;
        }

        void Directories(const std::string& file)
        {
            for (size_t at = file.find_first_of("\\/", 3); at != std::string::npos; at = file.find_first_of("\\/", at + 1))
                CreateDirectoryA(file.substr(0, at).c_str(), nullptr);
        }

        bool ReadAll(const std::string& file, Bytes& out)
        {
            const HANDLE handle = CreateFileA(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (handle == INVALID_HANDLE_VALUE)
                return false;
            std::unique_ptr<void, decltype(&CloseHandle)> opened(handle, &CloseHandle);
            LARGE_INTEGER size{};
            bool done = GetFileSizeEx(handle, &size) && size.QuadPart > 0 && UINT64(size.QuadPart) <= disk::kMaxFile;
            if (done)
            {
                out.resize(size_t(size.QuadPart));
                DWORD read{};
                done = ReadFile(handle, out.data(), DWORD(out.size()), &read, nullptr) && read == out.size();
            }
            if (!done)
                out.clear();
            return done;
        }
    }

    struct Pipelines::Cache
    {
        ComPtr<ID3D12Device> device;
        // Render thread only. A hit takes no lock.
        Table graphics;
        Table compute;
        // The tables retain all identities until Initialize replaces this cache.
        using Drawn = std::unordered_set<ID3D12PipelineState*>;
        std::unique_ptr<Drawn> drawn;

        // Each producer and pixel shader pair is checked once, by the container checksums. Only pipeline creation
        // reads this map, on either thread. Entries stay until the cache ends.
        struct Link
        {
            linkage::Result result;
            std::vector<BYTE> code;
        };
        using LinkId = std::array<BYTE, 32>;
        std::mutex linkLock;
        std::map<LinkId, Link> links;

        // Root signatures by their serialized bytes, so a pipeline created ahead of time has the frame's root.
        struct Root
        {
            std::shared_ptr<const Bytes> bytes;
            ComPtr<ID3D12RootSignature> root;
        };
        std::mutex rootLock;
        std::unordered_multimap<UINT64, Root> roots;
        std::unordered_map<ID3D12RootSignature*, std::shared_ptr<const Bytes>> rootBytes;

        // Pipelines created ahead of time wait here for their first lookup, which moves them into the tables.
        // ready is read without the lock first, so a frame with nothing waiting takes no lock. It changes only
        // under readyLock together with the tables, so under the lock it is their size. lastClaim is the steady
        // clock count of the latest claim, or of the end of the warm-up; the worker releases what stays unclaimed.
        std::mutex readyLock;
        Table readyGraphics;
        Table readyCompute;
        std::atomic<size_t> ready{};
        std::atomic<std::chrono::steady_clock::rep> lastClaim{};
        // Pipelines created ahead that no frame claimed for this long after the last claim are released. Tests build
        // with a shorter time.
#ifdef RAYLINK_DX12_STORE_READY_SECONDS
        static constexpr auto kReadyLifetime = std::chrono::seconds(RAYLINK_DX12_STORE_READY_SECONDS);
#else
        static constexpr auto kReadyLifetime = std::chrono::minutes(5);
#endif

        // The store worker owns the file. The frame only queues its first uses.
        std::string store;
        std::atomic<bool> persist{};
        std::mutex queueLock;
        std::condition_variable wake;
        std::vector<Use> queue;
        bool stop{};
        std::thread worker;

        ~Cache()
        {
            {
                std::lock_guard<std::mutex> guard(queueLock);
                stop = true;
            }
            wake.notify_all();
            if (worker.joinable())
                worker.join();
        }

        HRESULT Intern(const void* data, size_t size, ID3D12RootSignature** out)
        {
            const UINT64 hash = disk::Fnv(data, size);
            const auto match = [&]() -> ID3D12RootSignature* {
                const auto range = roots.equal_range(hash);
                for (auto it = range.first; it != range.second; ++it)
                    if (it->second.bytes->size() == size && std::memcmp(it->second.bytes->data(), data, size) == 0)
                        return it->second.root.Get();
                return nullptr;
            };
            {
                std::lock_guard<std::mutex> guard(rootLock);
                if (auto* found = match())
                {
                    found->AddRef();
                    *out = found;
                    return S_OK;
                }
            }
            // Creation runs without the lock; a second thread that made the same root adopts the first one.
            ComPtr<ID3D12RootSignature> made;
            const HRESULT hr = device->CreateRootSignature(0, data, size, IID_PPV_ARGS(&made));
            if (FAILED(hr))
                return hr;
            const auto* bytes = static_cast<const BYTE*>(data);
            auto kept = std::make_shared<const Bytes>(bytes, bytes + size);
            std::lock_guard<std::mutex> guard(rootLock);
            if (auto* found = match())
            {
                found->AddRef();
                *out = found;
                return S_OK;
            }
            rootBytes.emplace(made.Get(), kept);
            roots.emplace(hash, Root{ std::move(kept), made });
            *out = made.Detach();
            return S_OK;
        }

        std::shared_ptr<const Bytes> Serialized(ID3D12RootSignature* root)
        {
            std::lock_guard<std::mutex> guard(rootLock);
            const auto found = rootBytes.find(root);
            return found == rootBytes.end() ? nullptr : found->second;
        }

        // The pixel shader to create the pipeline with: a repaired copy when D3D12 would refuse the stage linkage.
        D3D12_SHADER_BYTECODE Pixel(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc)
        try
        {
            const auto& producer = desc.GS.BytecodeLength ? desc.GS : desc.DS.BytecodeLength ? desc.DS : desc.VS;
            LinkId id;
            const auto container = [&](const D3D12_SHADER_BYTECODE& code, BYTE* out)
            {
                const auto* bytes = static_cast<const BYTE*>(code.pShaderBytecode);
                if (!bytes || code.BytecodeLength < 20 || std::memcmp(bytes, "DXBC", 4)) return false;
                std::memcpy(out, bytes + 4, 16);
                return true;
            };
            if (!container(producer, id.data()) || !container(desc.PS, id.data() + 16)) return desc.PS;
            const auto chosen = [&](const Link& link)
            {
                return link.result == linkage::Result::Repaired ?
                    D3D12_SHADER_BYTECODE{link.code.data(), link.code.size()} : desc.PS;
            };
            {
                std::lock_guard<std::mutex> guard(linkLock);
                const auto found = links.find(id);
                if (found != links.end()) return chosen(found->second);
            }
            Link made;
            std::string report;
            made.result = linkage::Relink(producer, desc.PS, made.code, report);
            const Link* kept;
            bool first;
            {
                std::lock_guard<std::mutex> guard(linkLock);
                const auto placed = links.emplace(id, std::move(made));
                kept = &placed.first->second;
                first = placed.second;
            }
            if (first && (kept->result == linkage::Result::Repaired || kept->result == linkage::Result::Unrepairable))
            {
                if (pipeline_time::enabled) ++pipeline_time::stats.relinked;
                pipeline_time::ReportLink(kept->result == linkage::Result::Repaired, producer, desc.PS, report.c_str());
            }
            return chosen(*kept);
        }
        catch (const std::bad_alloc&)
        {
            // Without memory for the copy the original goes to the driver, which may refuse it as before.
            return desc.PS;
        }

        HRESULT Create(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** state)
        {
            D3D12_GRAPHICS_PIPELINE_STATE_DESC linked = desc;
            linked.PS = Pixel(desc);
            return device->CreateGraphicsPipelineState(&linked, IID_PPV_ARGS(state));
        }

        HRESULT Create(const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** state)
        {
            return device->CreateComputePipelineState(&desc, IID_PPV_ARGS(state));
        }

        template<class Desc, class Create>
        HRESULT Lookup(Table& table, const Desc& desc, ID3D12PipelineState** out, bool isCompute, Create create)
        {
            Hash hash;
            auto& timing = pipeline_time::stats;
            pipeline_time::Timer lookup{timing.lookup};
            if (!Key(hash, desc))
            {
                // Our own malformed description: its own code, so the scene never takes it for a driver's refusal
                // (E_INVALIDARG, whose draws it skips) and it still ends the frame.
                const HRESULT malformed = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
                if (pipeline_time::enabled) ++timing.invalid;
                pipeline_time::ReportFailure(isCompute, "key", malformed);
                return malformed;
            }
            const auto found = Find(table, hash.value, desc);
            if (found != table.end())
            {
                if (pipeline_time::enabled) ++(isCompute ? timing.computeHits : timing.graphicsHits);
                return found->second.state.CopyTo(out);
            }

            // First use of a pipeline the store worker created ahead of time.
            if (ready.load(std::memory_order_acquire))
            {
                auto node = Claim(isCompute, hash.value, desc);
                if (node)
                {
                    if (pipeline_time::enabled) ++timing.storeHits;
                    const auto placed = table.insert(std::move(node));
                    Remember({ isCompute ? disk::Kind::Compute : disk::Kind::Graphics, &placed->second, false });
                    return placed->second.state.CopyTo(out);
                }
            }

            ComPtr<ID3D12PipelineState> state;
            const auto start = pipeline_time::Start();
            const HRESULT hr = isCompute ? create(&state) : opaque::Graphics([&] { return create(&state); });
            if (pipeline_time::enabled)
            {
                (isCompute ? timing.compute : timing.graphics).Add(start);
                if (FAILED(hr))
                {
                    ++timing.driverFailures;
                    timing.lastFailure = hr;
                    pipeline_time::ReportFailure(isCompute, "driver", hr);
                }
            }
            if (FAILED(hr))
                return hr;
            // The worker may have published the same pipeline while the frame created it. Release that copy, so it
            // does not wait unclaimed and keep later misses on the lock.
            if (ready.load(std::memory_order_acquire))
                Claim(isCompute, hash.value, desc);
            try
            {
                Save saved;
                Key(saved, desc);
                const auto placed = table.emplace(hash.value, Entry{ desc.pRootSignature, std::move(saved.bytes), state });
                Remember({ isCompute ? disk::Kind::Compute : disk::Kind::Graphics, &placed->second, true });
            }
            catch (const std::bad_alloc&)
            {
                return E_OUTOFMEMORY;
            }
            return state.CopyTo(out);
        }

        // Moves a waiting pipeline out of the inbox. The caller keeps it or lets it go.
        template<class Desc>
        Table::node_type Claim(bool isCompute, size_t hash, const Desc& desc)
        {
            std::lock_guard<std::mutex> guard(readyLock);
            auto& waiting = isCompute ? readyCompute : readyGraphics;
            const auto it = Find(waiting, hash, desc);
            if (it == waiting.end())
                return {};
            ready.fetch_sub(1, std::memory_order_relaxed);
            lastClaim.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
            return waiting.extract(it);
        }

        void Remember(Use&& use)
        {
            if (persist.load(std::memory_order_relaxed))
                Queue(std::move(use));
        }

        void Queue(Use&& use)
        {
            {
                std::lock_guard<std::mutex> guard(queueLock);
                if (queue.size() >= kMaxQueued)
                {
                    ++pipeline_time::warm.dropped;
                    return;
                }
                queue.push_back(use);
            }
            wake.notify_one();
        }

        // Releases the pipelines created ahead that no frame claimed in time.
        void Expire()
        {
            Table graphicsLeft, computeLeft;
            {
                std::lock_guard<std::mutex> guard(readyLock);
                const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
                const auto idle = std::chrono::steady_clock::duration(now - lastClaim.load(std::memory_order_relaxed));
                if (!ready.load(std::memory_order_relaxed) || idle < kReadyLifetime)
                    return;
                graphicsLeft.swap(readyGraphics);
                computeLeft.swap(readyCompute);
                ready.store(0, std::memory_order_relaxed);
            }
            pipeline_time::warm.expired += unsigned(graphicsLeft.size() + computeLeft.size());
        }

        // Without a store to write, the worker stays only to release what the frame never claims.
        void Linger()
        {
            persist = false;
            std::unique_lock<std::mutex> guard(queueLock);
            while (!stop && ready.load(std::memory_order_relaxed))
            {
                queue.clear();
                if (!wake.wait_for(guard, std::chrono::seconds(1), [&] { return stop; }))
                {
                    guard.unlock();
                    Expire();
                    guard.lock();
                }
            }
        }

        // A stored pipeline created again, kept for a rewrite of the store.
        struct Warmed
        {
            const disk::Pipeline* record;
            ComPtr<ID3D12PipelineState> state;
        };

        struct Warmup
        {
            bool stale;    // a stored cached blob was refused: the file is written anew with this run's blobs
            bool finished; // every record was tried: neither a stop nor a lost device cut it short
        };

        // The worker: warm up from the file, rewrite it when needed, then append what the frame creates.
        void Run();
        void RunStore();
        Warmup Warm(const disk::Image& image, std::vector<Warmed>& again, std::unordered_set<UINT64>& known);
        bool Write(disk::Writer& writer, const Use& use, std::unordered_set<UINT64>& known);
    };

    namespace
    {
        UINT64 Identity(const Bytes& root, const Bytes& key)
        {
            return disk::Fnv(key.data(), key.size(), disk::Fnv(root.data(), root.size()));
        }

        disk::Span Cached(ID3D12PipelineState* state, ComPtr<ID3DBlob>& blob)
        {
            if (FAILED(state->GetCachedBlob(&blob)) || !blob)
                return {};
            return { static_cast<const BYTE*>(blob->GetBufferPointer()), blob->GetBufferSize() };
        }

        // A record of the file read now, with the cached blob of the pipeline this run created from it.
        void Rewrite(disk::Writer& writer, const disk::Image& image, const disk::Pipeline& record,
            ID3D12PipelineState* state)
        {
            const auto blob = [&](UINT id) {
                return id == disk::kNoBlob ? disk::kNoBlob : writer.Blob(image.blobs[id].data, image.blobs[id].size);
            };
            UINT stages[disk::kMaxStages];
            for (UINT i = 0; i < record.stageCount; ++i)
                stages[i] = blob(record.stages[i]);
            ComPtr<ID3DBlob> cached;
            writer.Add(record.kind, blob(record.root), stages, record.stageCount, record.shape, Cached(state, cached));
        }
    }

    Pipelines::Cache::Warmup Pipelines::Cache::Warm(const disk::Image& image, std::vector<Warmed>& again,
        std::unordered_set<UINT64>& known)
    {
        auto& warm = pipeline_time::warm;
        warm.stored = unsigned(image.pipelines.size());
        bool stale = false;
        for (const auto& record : image.pipelines)
        {
            {
                std::lock_guard<std::mutex> guard(queueLock);
                if (stop)
                    return { stale, false };
            }
            const auto& rootBlob = image.blobs[record.root];
            ComPtr<ID3D12RootSignature> root;
            Described described;
            const bool isCompute = record.kind == disk::Kind::Compute;
            const HRESULT interned = Intern(rootBlob.data, rootBlob.size, &root);
            if (Lost(interned))
                return { stale, false };
            if (FAILED(interned) || !Decode(record.shape.data, record.shape.size, isCompute, false, described))
            {
                ++warm.failed;
                continue;
            }
            const auto stage = [&](UINT index) {
                const UINT id = record.stages[index];
                return id == disk::kNoBlob ? D3D12_SHADER_BYTECODE{} :
                    D3D12_SHADER_BYTECODE{ image.blobs[id].data, image.blobs[id].size };
            };
            HRESULT hr;
            ComPtr<ID3D12PipelineState> state;
            Hash hash;
            Save saved;
            const auto build = [&](auto& desc) {
                desc.pRootSignature = root.Get();
                Key(hash, desc);
                Key(saved, desc);
                if (!stale && record.cached.size)
                {
                    auto withBlob = desc;
                    withBlob.CachedPSO = { record.cached.data, record.cached.size };
                    hr = Create(withBlob, &state);
                    if (SUCCEEDED(hr))
                    {
                        ++warm.cachedBlobs;
                        return;
                    }
                    if (Lost(hr))
                        return;
                    // Another adapter or driver, or a damaged blob: the descriptions stay good, the stored blobs
                    // are not offered again and the store is written anew with blobs from this run.
                    ++warm.refusedBlobs;
                    stale = true;
                }
                hr = Create(desc, &state);
            };
            if (isCompute)
            {
                auto& d = described.compute;
                d.CS = stage(0);
                build(d);
            }
            else
            {
                auto& d = described.graphics;
                d.VS = stage(0);
                d.PS = stage(1);
                d.DS = stage(2);
                d.HS = stage(3);
                d.GS = stage(4);
                build(d);
            }
            if (Lost(hr))
                return { stale, false };
            if (FAILED(hr))
            {
                ++warm.failed;
                continue;
            }
            known.insert(Identity(*Serialized(root.Get()), saved.bytes));
            again.push_back({ &record, state });
            {
                // The count changes with the table, so a frame holding the lock never sees an entry it does not count.
                std::lock_guard<std::mutex> guard(readyLock);
                (isCompute ? readyCompute : readyGraphics).emplace(hash.value, Entry{ root, std::move(saved.bytes), state });
                ready.fetch_add(1, std::memory_order_release);
            }
            ++warm.created;
        }
        return { stale, true };
    }

    bool Pipelines::Cache::Write(disk::Writer& writer, const Use& use, std::unordered_set<UINT64>& known)
    {
        const Entry& entry = *use.entry;
        const auto root = Serialized(entry.root.Get());
        Described described;
        const bool isCompute = use.kind == disk::Kind::Compute;
        if (!root || !Decode(entry.key.data(), entry.key.size(), isCompute, true, described))
            return false;
        if (!known.insert(Identity(*root, entry.key)).second)
            return false;
        ComPtr<ID3DBlob> blob;
        const disk::Span cached = Cached(entry.state.Get(), blob);
        UINT stages[disk::kMaxStages];
        const UINT count = isCompute ? 1 : disk::kMaxStages;
        for (UINT i = 0; i < count; ++i)
            stages[i] = writer.Blob(described.stages[i].data, described.stages[i].size);
        writer.Add(use.kind, writer.Blob(root->data(), root->size()), stages, count,
            { entry.key.data(), described.shape }, cached);
        return true;
    }

    void Pipelines::Cache::Run()
    try
    {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        RunStore();
        // On a sharing violation or device loss release the file image and
        // duplicate PSO references before waiting for unclaimed entries.
        Linger();
    }
    catch (...)
    {
        // The store is optional. A failed worker must not block frame creation.
        persist = false;
    }

    void Pipelines::Cache::RunStore()
    {
        auto& warm = pipeline_time::warm;
        Bytes file;
        ReadAll(store, file);
        disk::Image image = disk::Read(file.data(), file.size());
        std::vector<Warmed> again;
        std::unordered_set<UINT64> known;
        const Warmup warmed = Warm(image, again, known);
        lastClaim.store(std::chrono::steady_clock::now().time_since_epoch().count(), std::memory_order_relaxed);
        warm.done = true;
        {
            std::lock_guard<std::mutex> guard(queueLock);
            if (stop)
                return;
        }
        // A lost device cut the warm-up short: a rewrite now would lose the records not reached.
        if (!warmed.finished)
            return;

        // A missing, damaged, outdated or stale store is written again from what was created now. A second game
        // on this machine holding the file keeps this one from writing.
        const bool rewrite = !image.header || image.valid != file.size() || warmed.stale;
        Directories(store);
        const HANDLE handle = CreateFileA(store.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
            rewrite ? CREATE_ALWAYS : OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE)
            return;
        std::unique_ptr<void, decltype(&CloseHandle)> opened(handle, &CloseHandle);
        disk::Writer writer;
        Bytes pending;
        size_t written = 0;
        if (rewrite)
        {
            disk::Header(pending);
            for (const auto& done : again)
                Rewrite(writer, image, *done.record, done.state.Get());
        }
        else
        {
            writer.Seed(image);
            LARGE_INTEGER end{};
            SetFilePointerEx(handle, end, nullptr, FILE_END);
            written = file.size();
        }
        // The writer keeps digests only, so the file's bytes go now.
        again.clear();
        image = {};
        file.clear();
        file.shrink_to_fit();

        // Every first use of this run, for a rewrite when the file reaches its limit.
        std::vector<Use> used;
        const auto put = [&](const Bytes& bytes) {
            DWORD done{};
            return WriteFile(handle, bytes.data(), DWORD(bytes.size()), &done, nullptr) && done == bytes.size();
        };
        // The file restarts with the pipelines this run used. Unused records, such as shaders of earlier mod
        // versions, are left out; pipelines used later in the run are appended again.
        const auto compact = [&]() {
            ++warm.compacted;
            writer = disk::Writer{};
            known.clear();
            pending.clear();
            disk::Header(pending);
            for (const auto& use : used)
                Write(writer, use, known);
            auto chunk = writer.Take();
            pending.insert(pending.end(), chunk.begin(), chunk.end());
            LARGE_INTEGER begin{};
            if (pending.size() > disk::kMaxFile || !SetFilePointerEx(handle, begin, nullptr, FILE_BEGIN) ||
                !SetEndOfFile(handle))
                return false;
            if (!put(pending))
                return false;
            written = pending.size();
            pending.clear();
            return true;
        };
        for (;;)
        {
            auto chunk = writer.Take();
            pending.insert(pending.end(), chunk.begin(), chunk.end());
            if (!pending.empty())
            {
                const bool fits = written + pending.size() <= disk::kMaxFile;
                if (fits ? !put(pending) : !compact())
                {
                    // An empty file is started over by the next run.
                    LARGE_INTEGER begin{};
                    if (SetFilePointerEx(handle, begin, nullptr, FILE_BEGIN))
                        SetEndOfFile(handle);
                    return;
                }
                if (fits)
                    written += pending.size();
                pending.clear();
            }
            std::vector<Use> next;
            {
                std::unique_lock<std::mutex> guard(queueLock);
                while (!stop && queue.empty())
                {
                    // Waking now and then releases what the frame never claimed.
                    if (!wake.wait_for(guard, std::chrono::seconds(1), [&] { return stop || !queue.empty(); }))
                    {
                        guard.unlock();
                        Expire();
                        guard.lock();
                    }
                }
                if (queue.empty())
                    break;
                next.swap(queue);
            }
            used.reserve(used.size() + next.size());
            for (const auto& use : next)
            {
                used.push_back(use);
                // A claimed pipeline is already in the file unless a rewrite left it out.
                if (Write(writer, use, known) && use.created)
                    ++warm.written;
            }
        }
    }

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

    HRESULT Pipelines::Initialize(ID3D12Device* device, const char* store)
    {
        if (!device)
            return E_INVALIDARG;
        try
        {
            cache.reset();
            auto fresh = std::make_unique<Cache>();
            fresh->device = device;
            if (store && *store)
            {
                pipeline_time::warm.Reset();
                fresh->store = store;
                fresh->persist = true;
                fresh->worker = std::thread(&Cache::Run, fresh.get());
            }
            cache = std::move(fresh);
            return S_OK;
        }
        catch (const std::bad_alloc&)
        {
            return E_OUTOFMEMORY;
        }
        catch (const std::system_error&)
        {
            return E_FAIL;
        }
    }

    HRESULT Pipelines::Root(const void* bytes, size_t size, ID3D12RootSignature** out)
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (!cache)
            return E_UNEXPECTED;
        if (!bytes || !size)
            return E_INVALIDARG;
        try
        {
            return cache->Intern(bytes, size, out);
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
        return cache->Lookup(cache->graphics, desc, out, false, [&](ID3D12PipelineState** state)
        {
            sun_work::Span creation(sun_work::farGraphics);
            // The key keeps the original bytecode, so a repaired pixel shader never changes which entry is found.
            return cache->Create(desc, state);
        });
    }

    HRESULT Pipelines::Compute(const D3D12_COMPUTE_PIPELINE_STATE_DESC& desc, ID3D12PipelineState** out)
    {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (!cache)
            return E_UNEXPECTED;
        return cache->Lookup(cache->compute, desc, out, true, [&](ID3D12PipelineState** state)
        {
            return cache->Create(desc, state);
        });
    }
}
