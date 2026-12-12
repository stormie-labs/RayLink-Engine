#pragma once

// The frame owner records only starts. The last start closes the preceding
// period. File I/O happens outside that interval. Never stitch interrupted runs.
namespace dx12::trace
{
class FrameSeries
{
    static constexpr unsigned limit = 262144;
    std::unique_ptr<UINT64[]> ticks;
    UINT64 hz{};
    DWORD first{};
    unsigned count{};

    bool Write()
    {
        string_path name, path;
        xr_sprintf(name, "frame_probe_%lu_series_%llu.csv", GetCurrentProcessId(), ticks[0]);
        FS.update_path(path, "$logs$", name);
        FILE* file = nullptr;
        if (fopen_s(&file, path, "wbx") != 0 || !file) return false;
        fprintf(file, "qpc_hz,%llu,%u\nframe,start_qpc\n", hz, count);
        for (unsigned i = 0; i < count; ++i)
            fprintf(file, "%lu,%llu\n", first + i, ticks[i]);
        const bool failed = ferror(file) != 0;
        if (fclose(file) != 0 || failed) return false;
        Msg("* [frame-probe] saved %s", path);
        return true;
    }

    void Finish(const char* error)
    {
        if (error) Msg("! [frame-series] incomplete (%u starts): %s", count, error);
        else Msg("* [frame-series] complete");
        xrLogger::FlushLog();
        ticks.reset();
        count = 0;
        capture.Release();
    }

public:
    void Abort() { if (capture.Series()) Finish("loading"); }

    template<class Ready>
    void Begin(Ready ready)
    {
        if (!capture.Series()) return;
        if (!ready()) return Finish("world inactive or paused");
        // FrameMove increments dwFrame after this hook. Match the ID seen by Lua and EndFrame.
        const DWORD frame = Device.dwFrame + 1;
        if (!count)
        {
            LARGE_INTEGER frequency;
            if (!QueryPerformanceFrequency(&frequency) || frequency.QuadPart <= 0)
                return Finish("clock unavailable");
            hz = frequency.QuadPart;
            ticks.reset(new (std::nothrow) UINT64[limit]);
            if (!ticks) return Finish("allocation failed");
            first = frame;
        }
        const auto start = Now();
        if (frame < first || frame - first != count || (count && start <= ticks[count - 1]))
            return Finish("nonconsecutive frame or clock");
        ticks[count++] = start;
        if (start - ticks[0] >= 120 * hz) Finish(Write() ? nullptr : "CSV write failed");
        else if (count == limit) Finish("start capacity exhausted");
    }
};

inline FrameSeries series;
}
