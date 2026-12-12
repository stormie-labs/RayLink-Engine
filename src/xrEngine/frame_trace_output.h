#pragma once
#include "../Layers/xrRenderDX12/FrameTrace.h"

// Called on the main thread after the sampling window and worker joins.
// Absolute QPC ticks allow alignment with external stack or presentation samples.
namespace dx12::trace
{
inline void Save()
{
    const auto& passes = native::pass_names;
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
    fputs(",opaque_static_packets,opaque_static_sort_us,opaque_static_record_us"
          ",opaque_dynamic_packets,opaque_dynamic_sort_us,opaque_dynamic_record_us"
          ",opaque_sort_waits,opaque_sort_wait_us,opaque_pso_creates,opaque_pso_create_us,opaque_pso_max_us"
          ",opaque_draw_commands,opaque_target_prepares,opaque_target_binds,opaque_pso_selects,opaque_pso_binds", file);
    sun_work::Header(file);
    fputs(",lua_gc_steps,lua_gc_steps_us,lua_gc_step_max_us", file);
    fputs(",lua_gc_peak_start,lua_gc_peak_end,lua_gc_peak_step"
          ",lua_gc_cycle_start,lua_gc_cycle_end,lua_gc_cycle_bytes", file);
    sun_work::PacketHeader(file);
    fputs(",move_client_receive_us,move_game_events_us,move_spawn_events_us,move_level_inherited_us,move_spawn_sort_wait_us,move_spawn_sort_us,move_objects_us,move_scheduler_us", file);
    fputs(",move_scheduler_actor_rest_us,move_scheduler_actor_binder_dispatch_us,move_scheduler_other_us", file);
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
        const auto& work = row.opaque;
        const auto count = [&](long long value) { return work.measured ? value : -1LL; };
        const auto us = [&](long long ns) { return count((ns + 500) / 1000); };
        for (const auto* queue : { &work.statics, &work.dynamics })
            fprintf(file, ",%lld,%lld,%lld", count(queue->packets), us(queue->sortNs), us(queue->recordNs));
        fprintf(file, ",%lld,%lld,%lld,%lld,%lld", count(work.waits), us(work.waitNs),
            count(work.creates), us(work.createNs), us(work.maxCreateNs));
        fprintf(file, ",%lld,%lld,%lld,%lld,%lld", count(work.drawCommands), count(work.targetPrepares),
            count(work.targetBinds), count(work.psoSelects), count(work.psoBinds));
        sun_work::Write(file, row.sun);
        const double tickUs = 1000000. / frequency.QuadPart;
        fprintf(file, ",%llu,%.0f,%.0f", row.luaSteps, row.luaTicks * tickUs, row.luaLongest * tickUs);
        fprintf(file, ",%llu,%llu,%llu,%llu,%llu,%lld", row.luaPeakStart, row.luaPeakEnd,
            row.luaPeakStep, row.luaCycleStart, row.luaCycleEnd, row.luaCycleBytes);
        sun_work::WritePackets(file, row.sun);
        for (const auto& part : row.move)
            fprintf(file, ",%.0f", part.measured ? part.ticks * tickUs : -1.);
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
