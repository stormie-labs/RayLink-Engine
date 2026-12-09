#pragma once
#include "Scene/TextureLoads.h"
#include <map>

class CResourceManager;

namespace dx12
{
// The resource manager owns the name map and its lock. This registry owns the
// extra references for queued work and prefetch until the manager releases them.
class TextureRegistry
{
    friend class ::CResourceManager;
    CResourceManager& manager;
    scene::TextureLoads<ref_texture> loads;
    std::map<CTexture*, ref_texture> prefetched;

    ref_texture AcquireLocked(LPCSTR name);
    void QueueLocked(CTexture* texture, bool preloaded);
    xr_vector<ref_texture> Snapshot();
    void Collect();

public:
    explicit TextureRegistry(CResourceManager& owner) : manager(owner) {}
    TextureRegistry(const TextureRegistry&) = delete;
    TextureRegistry& operator=(const TextureRegistry&) = delete;

    void Queue(CTexture* texture);
    void Prefetch(LPCSTR name);
    void Drain();
};
}
