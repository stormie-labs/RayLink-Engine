// Anomaly Coop — what the UI and the input keep across a level. A session runs the world behind every window and moves the
// group whatever a player has open, so a level goes down under windows a single-player level change never had.
// Pure C++17, header-only, no engine dependencies: used by the engine and by the unit-test exe.
#pragma once

#include <cstdint>

namespace coop
{
namespace ui_rules
{
// The UI cursor is one object of the process. A level's dialogs die with it without closing (CUIGameSP::HideShownDialogs
// closes the inventory and a talk only: never a PDA, a script's window or a message box), so the "cursor on" of the last one
// stayed on over the next level. A main menu that is open is the one thing it still points at.
// facade: Level shutdown uses this cursor rule at the stock hook.
inline bool cursor_outlives_level(bool main_menu_open) { return main_menu_open; }

// The main menu closing: the cursor comes back for a dialog of the level that still wants it. The level it was shown for may
// be gone by now (a load runs "main_menu off"), and a stale one has nothing to come back for.
inline bool cursor_back_after_menu(bool shown_at_open, bool top_dialog_needs_it) { return shown_at_open && top_dialog_needs_it; }

// Device.seqRender runs from high to low, the last one drawn is on top. A loading screen a group holds stays registered at 0
// (CLoadScreenRenderer), so a menu opened with Esc lay under it: the player saw nothing, his clicks went to buttons he could
// not see, and the menu was simply there when the screen came off.
constexpr int kMenuRenderPriority = 4; // the stock place: 1 console, 3 a combo box's list
constexpr int kMenuOverLoadScreen = -1; // above the loading screen (0), under a tutorial (-2) and the cursor (-3)

inline int menu_render_priority(bool load_screen_on) { return load_screen_on ? kMenuOverLoadScreen : kMenuRenderPriority; }

// The screen owns input while held. A script can change the lock it wants behind the screen, for its own world only.
class LoadScreenInput
{
public:
	bool held() const { return held_; }

	bool begin(bool script_off, uint32_t world)
	{
		if (held_)
		{
			return false;
		}
		held_ = true;
		script_off_ = script_off;
		world_ = world;
		return true;
	}

	bool script_changed(bool off, uint32_t world)
	{
		if (!held_)
		{
			return off;
		}
		script_off_ = off;
		world_ = world;
		return true;
	}

	bool finish(uint32_t world)
	{
		held_ = false;
		return script_off_ && world_ == world;
	}

private:
	bool held_ = false;
	bool script_off_ = false;
	uint32_t world_ = 0;
};

// CUISequencer keeps game_tutorials.xml for the process, but a DXML script edits it in Lua: a mod's
// tutorial hook blanks the stock text of every "use" prompt and calls a function it generates in its own Lua state
// instead. Every world has a new Lua state (restart_all), so the XML is only good in the world that read it. Single player
// hid this: "press any key" starts a tutorial while the load is on, and that read the file again. A client has no such key.
inline bool tutorials_xml_reusable(bool read_before, bool boot_complete, uint32_t world_read, uint32_t world_now)
{
	return read_before && boot_complete && world_read == world_now;
}

// The Lua NPC relay pairs a stop with the local start of the same sequence, including same-name restarts.
inline uint32_t next_tutorial_id(uint32_t& serial)
{
	if (++serial == 0)
		++serial;
	return serial;
}
} // namespace ui_rules
} // namespace coop
