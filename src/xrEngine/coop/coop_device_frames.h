// Private to device.cpp.
#pragma once

#include "../../xrCoop/coop_continual_clock.h"
#include "../../xrCoop/coop_device_stalls.h"
#include "coop_hang_watchdog.h"
#include "frame_latency.h"

// coop: the freeze watcher's two lines (coop_device_stalls.h): a stretch without a pass of the main loop, told once at the stock
// limit by mt_FreezeThread, and its end, told by the pass that ends it (on_idle).
static coop::device::FrameWatch g_coop_frames;
static coop::RenderedFrames g_rendered_frames;

// coop: the hang watchdog reads the same mark
coop::device::FrameWatch& coop_hang_watchdog::frames()
{
	return g_coop_frames;
}

u32 CRenderDevice::RenderedFrame() const
{
	return g_rendered_frames.read();
}

// coop: a line coop_device_stalls.h made, if it made one
static void coop_tell(const coop::device::Text& line)
{
	if (line)
		Msg("%s", line.text);
}
