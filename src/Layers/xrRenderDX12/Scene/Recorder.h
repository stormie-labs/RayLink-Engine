#pragma once
#include "Object.h"
#include "GraphicsState.h"
#include "../Native/Frames.h"
#include "../Native/Bindings.h"
#include "../Native/Pipelines.h"
#include <memory>
#include <vector>

namespace dx12::scene
{
struct Submission
{
    HRESULT status = S_FALSE;
    UINT64 fence{};
};

// Single recording owner. A batch may start during loading, before any swap chain
// image exists. Submit(false) orders subsequent work without blocking the CPU.
class Recorder
{
public:
    ~Recorder();
    // store: this machine's pipeline file, see native::Pipelines::Initialize.
    HRESULT Initialize(ID3D12Device*, ID3D12CommandQueue*, UINT slots = 3, const char* store = nullptr);
    HRESULT Begin();
    HRESULT Submit(bool wait, native::FenceWait reason = native::FenceWait::Synchronize);
    HRESULT Discard();
    ID3D12Device* Device() const { return device.Get(); }
    ID3D12CommandQueue* Queue() const { return queue.Get(); }
    native::Frames& Frames() { return frames; }
    native::Bindings& Bindings() { return *bindings[index].current; }
    HRESULT RotateBindings();
    UINT64 BindingGeneration() const { return bindingGeneration; }
    native::Pipelines& Pipelines() { return pipelines; }
    ID3D12GraphicsCommandList* List() const { return frames.List(); }
    UINT64 Generation() const { return generation; }
    // Never recycle a context's stamp when external commands clear graphics.
    UINT64 NextFixedState() { return ++fixedSequence; }

    // Wrap any external commands that change graphics state or the pipeline
    // through List() or Frames().List(). Callbacks can reenter the scene while
    // the external writer is active, so every such draw must restore its state.
    class ExternalGraphics
    {
        Recorder& owner;
    public:
        explicit ExternalGraphics(Recorder& rec) : owner(rec) { ++owner.externalWriters; }
        ExternalGraphics(const ExternalGraphics&) = delete;
        ExternalGraphics& operator=(const ExternalGraphics&) = delete;
        ~ExternalGraphics() { --owner.externalWriters; owner.graphics = {}; }
    };

    GraphicsState& GraphicsForDraw()
    {
        if (externalWriters) graphics = {};
        return graphics;
    }

private:
    friend class Queries;
    struct OpenQuery
    {
        Microsoft::WRL::ComPtr<Object> owner;
        ID3D12QueryHeap* heap;
        D3D12_QUERY_TYPE type;
        UINT index;
    };
    std::vector<OpenQuery> openQueries;
    std::shared_ptr<Submission> pending;
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    // All pairs and their upload pages remain alive through this slot's fence.
    struct Slot
    {
        native::Bindings first;
        std::vector<std::unique_ptr<native::Bindings>> extra;
        native::Bindings* current = &first;
        size_t used{};
    };
    std::unique_ptr<Slot[]> bindings;
    native::Pipelines pipelines;
    native::Frames frames;
    GraphicsState graphics;
    UINT64 fixedSequence{};
    UINT externalWriters{};
    UINT count{}, index{};
    UINT64 generation{}, bindingGeneration{};
};
}
