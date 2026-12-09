#pragma once
#include <cstdint>
#include <memory>

namespace CDB
{
// The mandatory scratch array must be able to report allocation failure to
// the consumer. The engine allocator can enter its new-handler on the worker.
constexpr size_t IndexBytes(size_t triangles)
{
    constexpr size_t stride = 3 * sizeof(u32);
    return triangles <= SIZE_MAX / stride ? triangles * stride : 0;
}

struct FreeIndices
{
    void operator()(u32* indices) const { HeapFree(GetProcessHeap(), 0, indices); }
};

using TriangleIndices = std::unique_ptr<u32[], FreeIndices>;

inline TriangleIndices AllocateIndices(int triangles)
{
    const size_t bytes = triangles > 0 ? IndexBytes(size_t(triangles)) : 0;
    return TriangleIndices(bytes ? static_cast<u32*>(HeapAlloc(GetProcessHeap(), 0, bytes)) : nullptr);
}
}
