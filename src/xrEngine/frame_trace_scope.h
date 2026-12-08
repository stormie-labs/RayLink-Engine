#pragma once

#ifdef RAYLINK_DX12
#include "../Layers/xrRenderDX12/FrameTrace.h"
#define RL_FRAME_SPAN(part) dx12::trace::Span trace##part(dx12::trace::Part::part)
#define RL_FRAME_QUEUE(part) dx12::trace::Queue(dx12::trace::Part::part)
#else
#define RL_FRAME_SPAN(part) ((void)0)
#define RL_FRAME_QUEUE(part) ((void)0)
#endif
