#pragma once

#include <windows.h>
#include <string>

namespace RayLinkFsr
{
inline HMODULE LoadAdjacentRuntime(const void* ownerAddress, const wchar_t* name)
{
    HMODULE owner{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(ownerAddress), &owner))
        return nullptr;
    wchar_t path[32768];
    const auto length = GetModuleFileNameW(owner, path, ARRAYSIZE(path));
    if (!length || length >= ARRAYSIZE(path)) return nullptr;
    std::wstring file(path, length);
    file.resize(file.find_last_of(L"\\/") + 1);
    file += name;
    return LoadLibraryExW(file.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
}
}
