#pragma once
#include "../Layers/xrRenderDX12/FrameTrace.h"

// Called on the main thread after the sampling window and worker joins.
// Absolute QPC ticks allow alignment with external stack or presentation samples.
namespace dx12::trace
{
inline void Save()
{
    constexpr const char* passes[] = {"opaque", "details", "sun", "lights", "combine",
        "lighting", "reflections", "atmosphere", "blur", "final", "ambient", "indirect",
        "water", "contact", "local_contact", "aa", "post"};
    static_assert(sizeof(passes) / sizeof(*passes) == unsigned(native::Pass::Count));
    LARGE_INTEGER frequency;
    QueryPerformanceFrequency(&frequency);
    string_path name, path;
    xr_sprintf(name, "frame_probe_%lu_%llu.csv", GetCurrentProcessId(), Now());
    FS.update_path(path, "$logs$", name);
    FILE* file = nullptr;
    if (fopen_s(&file, path, "wb") != 0 || !file)
    {
        Msg("! [frame-probe] cannot open %s", path);
        return;
    }
    fprintf(file, "frame,tid,hz,start,end,submit_us,present_us,fence_wait_total_us,fence,marked_gpu_us");
    for (auto part : names)
        fprintf(file, ",%s_queue,%s_start,%s_end,%s_tid", part, part, part, part);
    for (auto pass : passes)
        fprintf(file, ",%s_start,%s_end,%s_gpu_us", pass, pass, pass);
    fputc('\n', file);
    for (unsigned i = 0; i < capacity; ++i)
    {
        const auto& row = capture.Rows()[i];
        fprintf(file, "%lu,%lu,%lld,%llu,%llu,%.0f,%.0f,%.0f,%llu,%.0f",
            row.frame, row.thread, frequency.QuadPart, row.start, row.end, row.submitUs, row.presentUs,
            row.totalWaitUs, row.gpu.submission, row.gpu.submission ? row.gpu.markedUs : -1.);
        for (const auto& part : row.parts)
            fprintf(file, ",%llu,%llu,%llu,%lu", part.queued, part.start, part.end, part.thread);
        for (unsigned j = 0; j < unsigned(native::Pass::Count); ++j)
            fprintf(file, ",%llu,%llu,%.0f", row.passes[j].start, row.passes[j].end, row.gpu.us[j]);
        fputc('\n', file);
    }
    const bool failed = ferror(file) != 0;
    if (fclose(file) != 0 || failed)
        Msg("! [frame-probe] incomplete %s", path);
    else
        Msg("* [frame-probe] saved %s", path);
}

inline void BeginFrame()
{
    bool allocationFailed = false;
    capture.Begin(&allocationFailed);
    if (allocationFailed) Msg("! [frame-probe] allocation failed");
}

inline void EndFrame(DWORD frame)
{
    if (!capture.End(frame)) return;
    Save();
    capture.Release();
}
}
