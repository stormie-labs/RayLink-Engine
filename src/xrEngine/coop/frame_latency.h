#pragma once

#ifdef RAYLINK_DX12
#include "../../Layers/xrRenderDX12/FrameLatency.h"
#endif

namespace frame_latency
{
#ifdef RAYLINK_DX12
// The start of a frame, before input and game logic: blocks while the display queue is full (r4_frame_latency).
inline void Wait()
{
	switch (dx12::latency::Wait())
	{
	case dx12::latency::Outcome::Paused:
		Msg("! [DX12] frame latency: %u waits in a row timed out, Present limits the queue for %u frames",
			dx12::latency::kTimeoutsInRow, dx12::latency::kPause);
		break;
	case dx12::latency::Outcome::Failed:
		Msg("! [DX12] frame latency: the wait failed (%lu), Present limits the queue for the rest of the run", GetLastError());
		break;
	default:
		break;
	}
}
#else
inline void Wait() {}
#endif

// Measure frame work after the queue wait, using a clock that still advances while the game is paused.
inline u32 StartFrameTime()
{
	Wait();
	return timeGetTime();
}
}
