// Anomaly Coop — the local console port: with -console_port [port] on the command line (port 47390 by default) a tool on the same
// PC (a stand script, an agent) connects over TCP to 127.0.0.1 and sends console lines, one per line; the game runs them on its
// main thread early in the next frame (not while a level loads), in order, exactly as typed ones. Each line is answered: "ok" when it
// is queued, "! refused: ..." when it is not (xrCoop/coop_console_port_rules.h). Without the key nothing listens. The port listens
// on the loopback address only and has no setting that opens it to the network. The first line of a connection must be the
// port's token: random, made at every start, written to "<log path without .log>.console_port_token" (the log names the file,
// never the token) and deleted when the port closes; without it, or on anything that looks like HTTP, the connection is closed.
// One connection at a time; the next one waits in the listen queue.
// Threads: the lines run on the main thread, from the device's frame list (Device.seqFrame) at the start of a frame, which the
// port joins only when it opens; one thread of the port accepts and reads, it never touches the console, the log, D3D or Lua.
// The port opens at the start of the device loop (Device.seqAppStart) and its end (seqAppEnd) stops and joins the thread. No
// stock file has a hook for the port.
#pragma once

namespace coop_console_port
{
// xrGame/coop/coop_console.cpp, at the process start: reads the command line; the port opens with the device loop when asked for.
ENGINE_API void install();
} // namespace coop_console_port
