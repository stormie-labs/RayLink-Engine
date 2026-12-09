#pragma once
#include "../xrRenderDX12/ShaderLoadTimings.h"

namespace shader_cache
{
// Package entries carry one CRC. Generated entries prepend a source CRC.
// Keep the reader alive through shader creation and unregister it on every exit.
template<class Create>
HRESULT Read(LPCSTR path, LPCSTR name, bool generated, u32 source, Create create)
{
    if (!FS.exist(path))
    {
        RL_SHADER_COUNT(absent);
        return E_FAIL;
    }

    RL_SHADER_TIME(cacheTime, cache);
    IReader* file = FS.r_open(path);
    if (!file)
    {
        // A rescan can remove the file between the two lookups.
        RL_SHADER_COUNT(absent);
        return E_FAIL;
    }
    struct Close
    {
        IReader* reader;
        ~Close() { FS.r_close(reader); }
    } close{file};

    if (file->length() <= (generated ? 8 : 4))
    {
        RL_SHADER_COUNT(truncated);
        return E_FAIL;
    }
    if (generated)
    {
        const u32 saved = file->r_u32();
        if (saved != source)
        {
            RL_SHADER_COUNT(sourceMismatch);
            Msg("~Shader cache source CRC mismatch for '%s': cached=0x%08x current=0x%08x, recompiling",
                name, saved, source);
            return E_FAIL;
        }
    }
    const u32 expected = file->r_u32();
    if (crc32(file->pointer(), file->elapsed()) != expected)
    {
        RL_SHADER_COUNT(bytecodeMismatch);
        return E_FAIL;
    }

    RL_SHADER_STOP(cacheTime);
    const HRESULT result = create(reinterpret_cast<DWORD*>(file->pointer()), file->elapsed());
    if (FAILED(result)) RL_SHADER_COUNT(rejected);
    else if (generated) RL_SHADER_COUNT(generatedHits);
    else RL_SHADER_COUNT(packageHits);
    return result;
}
}
