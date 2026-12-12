// Anomaly Coop — the performance overlay: frames per second, frame time, "1% low", the slowest frames and the process's memory
// in a corner of the screen. Console perf_overlay 0 off (the default), 1 one line, 2 the detailed block with the GPU: the frame's
// GPU time, the video memory and the slowest render passes (xrCoop/coop_gpu_passes_rules.h); perf_overlay_pos the corner,
// 0 top left .. 3 bottom right. The numbers and the text are xrCoop/coop_frame_stats_rules.h; this file measures and draws. The
// overlay is in the device's render list only while it is on, and the renderer times its passes only while perf_overlay 2 asks,
// so an overlay that is off costs nothing and no stock file has a hook for it. Every process with a window draws it the same
// way, in either mode: nothing here depends on a session. Main thread.
#pragma once

namespace coop
{
namespace gpu_passes
{
struct Report;
} // namespace gpu_passes
} // namespace coop

namespace coop_perf_overlay
{
// perf_overlay and perf_overlay_pos (xrGame/coop/coop_console.cpp, at the process start)
ENGINE_API void register_console();

// The renderer's GPU answer for perf_overlay 2. on: the overlay shows the GPU lines and asks at each refresh of its text (the
// renderer starts timing at the first ask); off: the overlay stopped showing them and the renderer drops its timers. False: no
// answer this time.
using GpuReport = bool (*)(bool on, coop::gpu_passes::Report& out);

// The renderer publishes its answer when its device is made and withdraws it (nullptr) before the device goes. Main thread.
ENGINE_API void publish_gpu_report(GpuReport report);
} // namespace coop_perf_overlay
