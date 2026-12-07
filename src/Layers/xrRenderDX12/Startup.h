#pragma once

#ifdef RAYLINK_DX12
namespace dx12 { bool Probe(); }
#endif

static int GraphicsProbeResult()
{
	// A launcher capability check must never start the game or write a profile.
	for (int i = 1; i < __argc; ++i)
	{
		if (_stricmp(__argv[i], "-raylink_probe_dx12") != 0) continue;
#ifdef RAYLINK_DX12
		return dx12::Probe() ? 0 : 54034;
#else
		return 54034;
#endif
	}

	return -1;
}

#ifdef RAYLINK_NVIDIA
static void AddGraphicsAttribution(HWND logoWindow, int splashW, int& splashH)
{
	// Keep the licensed mark on a separate line below the original artwork.
	CreateWindowExW(0, L"STATIC", L"NVIDIA RTX\u2122\r\nThis game uses NVIDIA DLSS and NVIDIA Reflex.",
		WS_CHILD | WS_VISIBLE | SS_CENTER, 0, splashH, splashW, 44, logoWindow,
		nullptr, GetModuleHandleW(nullptr), nullptr);
	splashH += 44;
}
#endif
