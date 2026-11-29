// The Steam overlay of a co-op player's process. The launcher's Steam mode names its steam_api64.dll in RAYLINK_STEAM_API
// and puts SteamAppId and SteamGameId in the environment. Steam's overlay hooks the renderer only when Steam is up before the
// first D3D device, and that is all this process wants of Steam: the lobby and the tunnel live in the launcher's helper process.
#include "stdafx.h"
#include "../coop_process.h"

namespace
{
struct Overlay
{
	FARPROC run_callbacks = nullptr;
	HANDLE stop = NULL; // set by coop_steam_overlay_stop: the pump returns
	HANDLE pump = NULL;
};
Overlay overlay;

DWORD WINAPI coop_steam_pump(LPVOID)
{
	// the callbacks every 100 ms, as long as the engine lives
	do
		reinterpret_cast<void(__cdecl*)()>(overlay.run_callbacks)();
	while (WaitForSingleObject(overlay.stop, 100) == WAIT_TIMEOUT);
	return 0;
}
} // namespace

void coop_steam_overlay_start()
{
	wchar_t path[1024];
	const DWORD length = GetEnvironmentVariableW(L"RAYLINK_STEAM_API", path, 1024);
	if (length == 0 || length >= 1024)
		return;
	HMODULE api = LoadLibraryExW(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!api)
	{
		Msg("! [coop] Steam overlay: cannot load the library (%u)", GetLastError());
		return;
	}
	typedef int(__cdecl * init_flat)(char*);
	const init_flat init = reinterpret_cast<init_flat>(GetProcAddress(api, "SteamAPI_InitFlat"));
	const FARPROC run_callbacks = GetProcAddress(api, "SteamAPI_RunCallbacks");
	if (!init || !run_callbacks)
	{
		Msg("! [coop] Steam overlay: this library has no flat API");
		return;
	}
	char error[1024] = {};
	const int result = init(error);
	if (result != 0)
	{
		Msg("! [coop] Steam overlay: Steam refused (%d): %s", result, error);
		return;
	}
	Msg("[coop] Steam overlay: on");
	overlay.run_callbacks = run_callbacks;
	// no pump without a way to stop it: it must not outlive the device and the engine
	overlay.stop = CreateEventW(NULL, TRUE, FALSE, NULL);
	if (overlay.stop)
		overlay.pump = CreateThread(NULL, 0, coop_steam_pump, NULL, 0, NULL);
	if (overlay.pump)
		return;
	Msg("! [coop] Steam overlay: no callback pump (%u)", GetLastError());
	if (overlay.stop)
		CloseHandle(overlay.stop);
	overlay.stop = NULL;
}

void coop_steam_overlay_stop()
{
	if (!overlay.pump)
		return;
	SetEvent(overlay.stop);
	WaitForSingleObject(overlay.pump, INFINITE);
	CloseHandle(overlay.pump);
	CloseHandle(overlay.stop);
	overlay.pump = NULL;
	overlay.stop = NULL;
}
