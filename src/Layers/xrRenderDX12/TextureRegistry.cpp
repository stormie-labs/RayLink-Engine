#include "stdafx.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "../../xrCore/_thread_types.h"
#include "ShaderLoadTimings.h"

namespace
{
xr_task_group textures_load_tasks;
}

// The caller holds manager.creationGuard from normalization through the returned pin.
ref_texture dx12::TextureRegistry::AcquireLocked(LPCSTR name)
{
    const auto I = manager.m_textures.find(name);
    if (I != manager.m_textures.end())
    {
        ref_texture owner(I->second);
        prefetched.erase(I->second);
        return owner;
    }
    ref_texture owner(xr_new<CTexture>());
    owner->dwFlags |= xr_resource_flagged::RF_REGISTERED;
    manager.m_textures.insert(mk_pair(owner->set_name(name), owner._get()));
    owner->Preload();
    if (Device.b_is_Ready)
    {
        if (strstr(name, "$user$") || !stricmp(name, "$null")) owner->Load();
        // coop: Only this first submission follows Preload under the registry lock.
        else QueueLocked(owner._get(), dx12::shader_load::EarlyBump());
    }
    return owner;
}

void dx12::TextureRegistry::Queue(CTexture* texture)
{
    xrCriticalSectionGuard guard(manager.creationGuard);
    QueueLocked(texture, false);
}

void dx12::TextureRegistry::QueueLocked(CTexture* texture, bool preloaded)
{
    char why[256]{};
    if (!loads.Queue(textures_load_tasks, ref_texture(texture), why, sizeof(why), preloaded))
        Msg("! [texture] cannot queue '%s': %s", texture->cName.c_str(), why);
}

void dx12::TextureRegistry::Prefetch(LPCSTR name)
{
    xrCriticalSectionGuard guard(manager.creationGuard);
    ref_texture owner = manager._CreateTexture(name);
    if (owner._get()) prefetched.emplace(owner._get(), owner);
}

// Declare pins before the guard so a final release can wait outside the lock.
void dx12::TextureRegistry::Collect()
{
    decltype(loads.Collect()) completed;
    xrCriticalSectionGuard guard(manager.creationGuard);
    completed = loads.Collect();
}

void dx12::TextureRegistry::Drain()
{
    textures_load_tasks.wait();
    decltype(loads.Collect()) completed;
    decltype(prefetched) owners;
    xrCriticalSectionGuard guard(manager.creationGuard);
    completed = loads.Collect();
    owners.swap(prefetched);
}

// Pin the entire traversal under the registry lock. Workers can then load or
// unload independently of lookups and final releases on the calling thread.
xr_vector<ref_texture> dx12::TextureRegistry::Snapshot()
{
    xr_vector<ref_texture> result;
    xrCriticalSectionGuard guard(manager.creationGuard);
    result.reserve(manager.m_textures.size());
    for (const auto& entry : manager.m_textures)
        result.emplace_back(entry.second);
    return result;
}

template<>
void resptr_base<CTexture>::_dec()
{
    if (!p_) return;
    auto& refs = p_->dwReference;
    auto count = refs.load(std::memory_order_relaxed);
    while (count > 1)
    {
        if (refs.compare_exchange_weak(count, count - 1, std::memory_order_acq_rel, std::memory_order_relaxed))
            return;
    }

    // A lookup can acquire another reference while we wait. Only unlink if the
    // decrement is still final, before destruction can wait for a loader.
    auto* manager = DEV;
    {
        xrCriticalSectionGuard guard(manager->creationGuard);
        if (refs.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
        if (p_->dwFlags & xr_resource_flagged::RF_REGISTERED)
        {
            auto& textures = manager->m_textures;
            const auto it = textures.find(p_->cName.c_str());
            if (it != textures.end() && it->second == p_)
                textures.erase(it);
            else
                Msg("! ERROR: Failed to find texture surface '%s'", p_->cName.c_str());
            p_->dwFlags &= ~xr_resource_flagged::RF_REGISTERED;
        }
    }
    xr_delete(p_);
}

void CResourceManager::DeferredUpload()
{
    if (!RDEVICE.b_is_Ready) return;
    auto textures = textureRegistry.Snapshot();
    Msg("CResourceManager::DeferredUpload -> START, size = %d", u32(textures.size()));
    CTimer timer;
    timer.Start();
    const DWORD caller = GetCurrentThreadId();
    xr_parallel_foreach(textures.begin(), textures.end(), [caller](const ref_texture& texture)
    {
        if (caller != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
        texture->Load();
    });
    Msg("texture loading time: %d", timer.GetElapsed_ms());
}

void CResourceManager::DeferredUnload()
{
    if (!RDEVICE.b_is_Ready) return;
    auto textures = textureRegistry.Snapshot();
    xr_parallel_foreach(textures.begin(), textures.end(), [](const ref_texture& texture)
    {
        texture->Unload();
    });
}
