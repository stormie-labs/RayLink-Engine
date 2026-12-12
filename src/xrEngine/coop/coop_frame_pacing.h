// Anomaly Coop — frame pacing smoothing (frame_pacing_smooth, 0 by default): with 1, a frame ready early waits before it is
// presented until the interval most recent frames need has passed (xrEngine/frame_pacing.h), with the waits of frame_limiter.h.
// Off, nothing is registered and nothing changes. The setting is the player's own and works the same in either mode; a process
// without a window (a server) never paces. No stock file has a hook for it.
// Threads: the main thread only, last in the device's render list (Device.seqRender), before the frame is presented.
#pragma once

namespace coop_frame_pacing
{
// xrGame/coop/coop_console.cpp, at the process start: registers frame_pacing_smooth.
ENGINE_API void register_console();
} // namespace coop_frame_pacing
