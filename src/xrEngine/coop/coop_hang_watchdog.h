// Anomaly Coop — the hang watchdog (hang_watchdog_sec, 60 by default, 0 = off): when the main thread begins no pass of its loop
// for that long, the process logs "! [hang] ..." (flushed first: a dump of its own process stops every thread and may not
// end), writes a stack report of the main thread and a minidump into the logs folder, logs the dump's name and closes. It reads
// the pass mark of the main loop (coop::device::FrameWatch) that the device's on_idle sets and the stock freeze watcher reads
// (coop_device_frames.h, which owns it), so no stock file has a hook for it.
// A stretch where the frame stands legitimately does not count (coop::device::HangClock): blocking work the game announced
// (blocking_work), a load step (g_loading_events), a device being made or remade (vid_restart), a modal loop of the window
// (dragging, a menu), a dialog box of the main thread, a debugger, a crash being handled, and a look that comes long after the
// one before (the watcher stood too: the process frozen, the PC asleep). A paused game and a minimised or inactive window
// still run passes of the loop, so they need no excuse.
// Every process runs it: client, host, world server, map servers. Threads: one watcher thread, started at the start of the
// device loop and stopped and joined at its end (Device.seqAppStart / seqAppEnd); it reads the pass mark and the window
// state, and touches nothing of the game.
#pragma once

#include "../../xrCoop/coop_device_stalls.h"

namespace coop_hang_watchdog
{
// The pass mark of the main loop (defined in coop_device_frames.h, private to device.cpp).
coop::device::FrameWatch& frames();

// This thread is about to block in legitimate work that runs no pass of the loop (coop::on_blocking_work: a level load or one
// of its stages, a save, a level torn down, a device reset, a window switch, a joining world saved or written): the pass
// standing now is excused for link_hold::kLoadHoldMs (coop::device::BlockingMark). Any thread.
ENGINE_API void blocking_work();

// xrGame/coop/coop_console.cpp, at the process start: hang_watchdog_sec, and the watcher joins the device loop's start and end.
ENGINE_API void install();
} // namespace coop_hang_watchdog
