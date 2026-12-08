#pragma once
#include <d3d12.h>
#include <cstring>

namespace dx12::scene
{
// Exact command arguments, shared by all contexts recording into one list.
// Graphics root arguments survive compute dispatches on the same heaps.
struct GraphicsState
{
    template<class T, UINT Capacity = 1> struct Values
    {
        T values[Capacity]{};
        UINT count = UINT_MAX;

        // Compare the bytes sent to D3D, including the bit patterns of floats.
        bool Changed(const T* next, UINT size = 1)
        {
            const size_t bytes = sizeof(T) * size;
            if (count == size && !std::memcmp(values, next, bytes)) return false;
            std::memcpy(values, next, bytes);
            count = size;
            return true;
        }
    };

    // A table costs one DWORD of the 64-DWORD D3D12 root signature budget.
    D3D12_GPU_DESCRIPTOR_HANDLE tables[D3D12_MAX_ROOT_COST]{};
    UINT64 validTables{};
    bool TableChanged(UINT index, D3D12_GPU_DESCRIPTOR_HANDLE handle)
    {
        const UINT64 bit = UINT64{1} << index;
        if ((validTables & bit) && tables[index].ptr == handle.ptr) return false;
        validTables |= bit;
        tables[index] = handle;
        return true;
    }

    UINT64 boundHeaps{};
    // Identifies the last validated OM, raster and topology arguments on this list.
    UINT64 fixedState{};
    ID3D12PipelineState* pipeline{};
    ID3D12RootSignature* root{};
    Values<D3D12_CPU_DESCRIPTOR_HANDLE, 8> targets;
    D3D12_CPU_DESCRIPTOR_HANDLE depth{};
    Values<UINT> stencil;
    Values<float, 4> blend;
    Values<D3D12_VIEWPORT, 16> viewports;
    Values<RECT, 16> scissors;
    Values<D3D_PRIMITIVE_TOPOLOGY> topology;
    Values<D3D12_VERTEX_BUFFER_VIEW, 32> vertices;
    Values<D3D12_INDEX_BUFFER_VIEW> indices;
};
}
