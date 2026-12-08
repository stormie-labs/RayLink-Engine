#pragma once
#include "Diagnostics.h"

namespace dx12
{
inline void RequireStartup(HRESULT status, const char* operation)
{
    if (SUCCEEDED(status)) return;
    if (status == DXGI_ERROR_NOT_FOUND)
        Msg("! DX12 startup failed at %s (0x%08X). Reconnect an active display and restart.", operation, unsigned(status));
    else
        Msg("! DX12 startup failed at %s (0x%08X). Check the graphics driver and restart.", operation, unsigned(status));
    xrLogger::FlushLog();
    ExitProcess(54034);
}

inline void Require(HRESULT status, const char* operation)
{
    if (SUCCEEDED(status)) return;
    ReportRemoval();
    char note[256]{};
    Debug.device_lost_note_of(status, note, sizeof(note));
    Msg("! DX12 %s failed (0x%08X)%s", operation, unsigned(status), note);
    xrLogger::FlushLog();
    // A failed drain can leave outstanding GPU work. Never release its resources
    // or resize the swap chain if the engine error dialog returns.
    bool ignored = false;
    Debug.error(status, operation, DEBUG_INFO, ignored);
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(status));
    ExitProcess(static_cast<UINT>(status));
}
}
