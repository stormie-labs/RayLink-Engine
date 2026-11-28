// The process startup of the two modes, called by WinMain (x_ray.cpp) at the stock lifecycle points and in their order.
// A server's windowless process (srv/coop_server_process.cpp) reads its key first, before the mutex, the splash and the core;
// a co-op player's process starts the Steam overlay (hostplay/coop_steam_process.cpp) before the first D3D device and joins
// its pump before the device and the engine go away.
#pragma once

// -coop_mapserver or -coop_dedicated on the command line: g_dedicated_server, and g_coop_dedicated for the world server
void coop_headless_read_key(LPCSTR command_line);
// The core's logger callback: the world server's console window, none for every other process
xrLogger::LogCallback coop_process_log_callback();
// After the core: a server's process plays no sound (the world server) or keeps its sounds silent (a map server)
void coop_process_configure_sound();
// A co-op player's process: Steam up before the first D3D device, so its overlay hooks the renderer
void coop_steam_overlay_start();
// Stops the overlay's callback pump and waits for it: no callback runs while the device and the engine are destroyed
void coop_steam_overlay_stop();
