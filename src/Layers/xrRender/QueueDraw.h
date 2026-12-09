#pragma once
#include "ShadowMode.h"

namespace dx12 { class QueueSort; }

namespace R_dsgraph
{
// The caller owns the queues and any pending sort for the duration of this call.
void DrawQueues(RenderQueueArray& queues, u32 priority, bool clear, bool staticGeometry,
    ShadowMode shadow = ShadowMode::None, dx12::QueueSort* pending = nullptr);
}
