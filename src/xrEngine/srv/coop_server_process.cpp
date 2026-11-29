// The startup of a server's process. -coop_mapserver <level> <gvid> <port> <token>: a map server, the windowless process of the
// game that leads a level for the host; -coop_dedicated [port]: the world server without a player, the same process with a
// console window (docs/DEDICATED_HOST.md). Their arguments are read in xrGame, only the key matters here, before anything
// starts: it decides the mutex, the splash, the crash dialogs.
#include "stdafx.h"
#include "../coop_process.h"
#include "../IGame_Persistent.h"
#include "coop_host_console.h"
#include "../../xrCoop/srv/coop_dedicated_rules.h"

extern int g_svDedicateServerUpdateReate;

void coop_headless_read_key(LPCSTR command_line)
{
	static const char key[] = "-coop_mapserver";
	LPCSTR found = strstr(command_line, key);
	const char after = found ? found[sizeof(key) - 1] : '\0';
	const bool map_server = found && (found == command_line || found[-1] == ' ') && (after == ' ' || after == '\0');
	g_coop_dedicated = !map_server && coop::dedicated::has_key(command_line);
	if (!map_server && !g_coop_dedicated)
		return;

	g_dedicated_server = true;
	g_svDedicateServerUpdateReate = 30;
	Debug.set_silent_fatal();
	if (g_coop_dedicated)
		coop_console::open();

	// A process with no visible window is the first thing Windows 11 throttles: the timer falls back to 15.6 ms (the frame's
	// Sleep makes 22 frames of the 30) and EcoQoS moves it to the slow cores. Loaded by hand, _WIN32_WINNT is older than this.
	typedef BOOL(WINAPI* set_process_information)(HANDLE, int, PVOID, DWORD);
	const set_process_information set_information = reinterpret_cast<set_process_information>(
		GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation"));
	if (set_information)
	{
		// PROCESS_POWER_THROTTLING_STATE: version 1, the execution speed (1) and the timer resolution (4) under control, neither on
		struct { ULONG version, control_mask, state_mask; } state = { 1, 1 | 4, 0 };
		set_information(GetCurrentProcess(), 4 /* ProcessPowerThrottling */, &state, sizeof(state));
	}
}

xrLogger::LogCallback coop_process_log_callback()
{
	return g_coop_dedicated ? coop_console::log_line : nullptr;
}

void coop_process_configure_sound()
{
	if (g_coop_dedicated)
		Core.ParamsData.set(ECoreParams::nosound); // and no Steam: the host's process holds it for this PC
	else if (g_dedicated_server)
		psSoundSilent = true; // the game of a level needs its sounds, nobody to hear them
}
