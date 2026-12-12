#pragma once

#ifdef RAYLINK_DX12
#include "../Layers/xrRenderDX12/FrameTrace.h"
#define RL_FRAME_SPAN(part) dx12::trace::Span trace##part(dx12::trace::Part::part)
#define RL_FRAME_QUEUE(part) dx12::trace::Queue(dx12::trace::Part::part)
// The temporary lives through the call and preserves its return value.
#define RL_LUA_STEP(call) dx12::trace::MeasureLuaStep([&] { return (call); })
#else
#define RL_FRAME_SPAN(part) ((void)0)
#define RL_FRAME_QUEUE(part) ((void)0)
#define RL_LUA_STEP(call) (call)
#endif

namespace frame_trace
{
template<class Tasks, class Task>
inline void RunLuaGC(Tasks& tasks, Task& task)
{
    RL_FRAME_QUEUE(LuaGC);
    tasks.run(task);
}
}
