// Anomaly Coop — the pause stock puts on a single player level that finished loading in a window without the focus
// (xrEngine/device.cpp, Pause(..., "application start"); it holds until the window is activated). A new game that loads
// behind another window must not stand paused with g_always_active on. Always-active keeps a window without the focus running
// everywhere else (CRenderDevice::OnWM_Activate: not in fullscreen, g_screenmode 2), and now at the start too, with the same
// exception. Pure C++17, header-only, no engine dependencies: used by the engine and by the unit-test exe
// (tests/test_device_rules.cpp).
#pragma once

#include <cstdint>

namespace coop
{
namespace device
{
inline bool pauses_at_start(bool single_player, bool window_has_focus, bool always_active, int screen_mode)
{
	if (!single_player || window_has_focus)
		return false;
	return !(always_active && screen_mode != 2);
}

inline bool prefer_matching_startup_monitor(bool exclusive_fullscreen, bool cursor_matches_mode, unsigned matching_monitors)
{
	return exclusive_fullscreen && !cursor_matches_mode && matching_monitors == 1;
}

// vid_monitor Auto before the device exists (xrEngine InitMonitor -> ResolveAutoStartupMonitor). Stock Auto is the display
// under the cursor: with a fullscreen size saved and the cursor on a display without that mode, DXGI falls back to its
// first mode (a world loaded at 800x1280). In exclusive fullscreen the one
// display whose desktop is the saved size is taken when the cursor's display cannot show that size; none or several keep
// the cursor's, and so do borderless and windowed. The cursor's display shows the size when its desktop is that size or
// its mode list has it: 1920x1080 fullscreen on a 2560x1440 desktop is an ordinary choice, and a 1080p second display
// must not take the game then.
struct startup_display
{
	unsigned desktop_width;
	unsigned desktop_height;
	bool lists_mode; // the display's own mode list has the saved size (read for the cursor's display)
};

// Index into `displays` of the display to start on; -1 keeps the cursor's display.
inline int auto_startup_display(bool exclusive_fullscreen, unsigned width, unsigned height, const startup_display& cursor,
                                const startup_display* displays, unsigned count)
{
	if (width == 0 || height == 0)
		return -1;
	const bool cursor_shows_mode = cursor.lists_mode || (cursor.desktop_width == width && cursor.desktop_height == height);
	int match = -1;
	unsigned matches = 0;
	for (unsigned i = 0; i < count; ++i)
	{
		if (displays[i].desktop_width == width && displays[i].desktop_height == height)
		{
			match = static_cast<int>(i);
			++matches;
		}
	}
	return prefer_matching_startup_monitor(exclusive_fullscreen, cursor_shows_mode, matches) ? match : -1;
}

// The size of a borderless or fullscreen swap chain (xrRenderDX10 CHW::selectResolution). Exclusive fullscreen (screen mode 2)
// shows the saved vid_mode only when the output has it: in its own mode list, or as its desktop (a rotated output lists its
// modes unrotated). A saved size the output lacks (the game on another monitor, a mode the monitor lost) takes the output's
// desktop for this session, `desktop_instead` set so the caller says it once; the saved vid_mode is left as the player set
// it. With no mode list or no desktop nothing proves the saved size wrong and it stays. Windowed and borderless draw the
// saved size into a window, which takes any size: it stays. No saved size yet takes the desktop.
struct video_mode
{
	uint32_t width;
	uint32_t height;
};

struct video_mode_choice
{
	video_mode mode;
	bool desktop_instead;
};

inline bool same_video_mode(const video_mode& a, const video_mode& b)
{
	return a.width == b.width && a.height == b.height;
}

inline video_mode_choice choose_video_mode(int screen_mode, const video_mode& saved, const video_mode* listed, uint32_t count,
                                           const video_mode& desktop)
{
	if (saved.width == 0 || saved.height == 0)
		return {desktop, false};
	const bool desktop_known = desktop.width != 0 && desktop.height != 0;
	if (screen_mode != 2 || count == 0 || !desktop_known || same_video_mode(saved, desktop))
		return {saved, false};
	for (uint32_t i = 0; i < count; ++i)
	{
		if (same_video_mode(listed[i], saved))
			return {saved, false};
	}
	return {desktop, true};
}

inline bool defer_monitor_change(bool level_present, bool level_can_pause)
{
	return level_present && !level_can_pause;
}
} // namespace device
} // namespace coop
