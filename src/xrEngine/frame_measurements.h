#pragma once

#include "frame_trace_scope.h"
#ifdef RAYLINK_DX12
#include "frame_trace_output.h"
#include "frame_trace_series.h"
#include "frame_comparison_output.h"
#endif

namespace frame_measurements
{
// Only the frame owner changes renderer switches. Finish after all workers
// have joined, even when a command requested cancellation during this frame.
#ifdef RAYLINK_DX12
inline void Loading() { dx12::trace::series.Abort(); dx12::compare::Abort("loading"); }

template<class Ready>
inline void Begin(Ready ready)
{
    if (dx12::compare::Busy()) dx12::compare::BeginComparison(ready());
    dx12::trace::series.Begin(ready);
    dx12::trace::BeginFrame();
}

inline void End(DWORD frame)
{
    dx12::trace::EndFrame(frame);
    dx12::compare::EndComparison();
}
#else
inline void Loading() {}
template<class Ready> inline void Begin(Ready) {}
inline void End(DWORD) {}
#endif
}
