#pragma once
#include "FrameComparison.h"
#include "FrameTrace.h"
#include "../xrRenderPC_R4/CanopyShader.h"
#include <mutex>

namespace dx12::compare
{
inline std::mutex commands;
inline bool Flag(const char* name)
{
    char value[2]{};
    return GetEnvironmentVariableA(name, value, 2) == 1 && value[0] == '1';
}
}

class CCC_FrameCompare final : public IConsole_Command
{
public:
    explicit CCC_FrameCompare(LPCSTR name) : IConsole_Command(name) { bEmptyArgsHandled = TRUE; }
    void Save(IWriter*) override {}
    void Execute(LPCSTR args) override
    {
        using namespace dx12::compare;
        if (g_dedicated_server) { Msg("* [frame-compare] unavailable on server"); return; }
        std::lock_guard<std::mutex> lock(commands);
        if (args && !strcmp(args, "stop")) { Cancel(); return; }
        Feature feature;
        if (args && !strcmp(args, "noise")) feature = Noise;
        else if (args && !strcmp(args, "draw"))
        {
            if (Flag("RAYLINK_DX12_NO_DRAW_REUSE")) { Msg("* [frame-compare] draw reuse disabled"); return; }
            feature = Draw;
        }
        else if (args && !strcmp(args, "images"))
        {
            if (Flag("RAYLINK_DX12_NO_SRV_PATCH")) { Msg("* [frame-compare] image reuse disabled"); return; }
            feature = Images;
        }
        else if (args && !strcmp(args, "trees"))
        {
            if (!dx12::CanopyEnabled()) { Msg("* [frame-compare] requires RAYLINK_DX12_CANOPY=1 at startup"); return; }
            feature = Canopy;
        }
        else if (args && !strcmp(args, "constants"))
        {
            if (!Flag("RAYLINK_DX12_DIRECT_CBV")) { Msg("* [frame-compare] requires RAYLINK_DX12_DIRECT_CBV=1 at startup"); return; }
            feature = Direct;
        }
        else if (args && !strcmp(args, "queue"))
        {
            if (!Flag("RAYLINK_DX12_QUEUE_SORT")) { Msg("* [frame-compare] requires RAYLINK_DX12_QUEUE_SORT=1 at startup"); return; }
            feature = Queue;
        }
        else { Msg("* r4_frame_compare noise | draw | images | trees | constants | queue | stop"); return; }
        if (dx12::trace::capture.Busy() || !Request(feature)) { Msg("* [frame-compare] capture busy"); return; }
        Msg("* [frame-compare] %s requested. Close console, hold camera still for about 145 seconds. %s",
            args, feature == Noise ? "Both paths normal" : "A=disabled B=normal");
    }
};
