#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <vector>

namespace dx12::native
{
// One recording owner per frame slot. Keep alive until the slot fence completes.
class Bindings
{
public:
    Bindings() = default;
    Bindings(const Bindings&) = delete;
    Bindings& operator=(const Bindings&) = delete;

    HRESULT Initialize(ID3D12Device*);
    // Only after the slot fence. Previously returned addresses and tables expire here.
    void Reset();
    // Power-of-two alignment. Use 256 for constant buffers (tail padding is zeroed).
    HRESULT Upload(const void* data, size_t bytes, UINT alignment, D3D12_GPU_VIRTUAL_ADDRESS* address);
    // Sources must be CPU-only descriptors of the requested type. Fixed heaps hold
    // 65536 resources and 2048 samplers. Exhaustion returns ERROR_INSUFFICIENT_BUFFER
    // as an HRESULT and leaves all previous tables valid until Reset.
    HRESULT Table(D3D12_DESCRIPTOR_HEAP_TYPE type, const D3D12_CPU_DESCRIPTOR_HANDLE* sources,
        UINT count, D3D12_GPU_DESCRIPTOR_HANDLE* out);
    // Ordered views are written directly to this recording's resource heap.
    // A zero-initialized entry represents an unbound constant buffer.
    HRESULT ConstantTable(const D3D12_CONSTANT_BUFFER_VIEW_DESC* views, UINT count,
        D3D12_GPU_DESCRIPTOR_HANDLE* out);
    bool HasResourceSlot() const { return resources.used < resources.capacity; }
    HRESULT Bind(ID3D12GraphicsCommandList*) const;

private:
    struct Heap
    {
        Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> storage;
        D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
        D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
        UINT capacity{}, used{}, stride{};
        HRESULT Reserve(UINT count, D3D12_CPU_DESCRIPTOR_HANDLE& start, D3D12_GPU_DESCRIPTOR_HANDLE& table);
    };
    struct Page
    {
        Microsoft::WRL::ComPtr<ID3D12Resource> storage;
        D3D12_GPU_VIRTUAL_ADDRESS base{};
        unsigned char* mapped{};
        size_t capacity{}, used{};
    };
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Heap resources, samplers;
    std::vector<Page> pages;
    size_t hotPage{};
};
}
