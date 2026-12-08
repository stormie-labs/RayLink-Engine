// Anomaly Coop — the host's emergency autosaves coop_auto_N. See coop_autosave.h.
#include "stdafx.h"
#include "pch_script.h"
#include "coop_autosave.h"
#include "coop_manager.h"
#include "coop_script.h"
#include "xrCoop/coop_mode.h"
#include "coop_survival.h"
#include "coop_rest.h"
#include "coop_lua.h" // lua_api::fill
#include "xrCoop/coop_lua_fn.h" // luafn::call_named: coop_game_settings.on_autosave

#include "../../xrEngine/XR_IOConsole.h"
#include "../../xrEngine/xr_ioc_cmd.h"
#include "ai_space.h"
#include "script_engine.h"
#include "Level.h"
#include "Actor.h"

#include <string>
#include <vector>

extern string_path g_last_saved_game;

namespace coop
{
namespace autosave
{
namespace
{
// ---------------------------------------------------------------- tuning

// The name a save is written under before it becomes a slot. parse_slot rejects it (test autosave_names), so a pair that
// a crash left half written is never listed in the Restore window and never restored.
constexpr LPCSTR kTempStem = "coop_auto_tmp";
// The old pair of a slot waits under this name while the new pair is moved in (swap_in). Not a slot either.
constexpr LPCSTR kBackupStem = "coop_auto_bak";
// A timed or requested save waits for a good moment no longer than this (the max_postpone_ms of timer_due).
constexpr u32 kMaxPostponeMs = 120000;
// A request that found no way to save for this long is dropped: the world it was meant to keep moved on long ago.
constexpr u64 kRequestLifeMs = 300000;
// CALifeStorageManager::save starts the file with u32(-1), the version and the size: less is not a save.
constexpr int kMinSaveBytes = 12;
// Moving a finished file can meet a virus scanner or a sync client that holds it for a moment.
constexpr u32 kMoveTries = 8;
constexpr DWORD kMoveRetryMs = 50;
// A save whose slot cannot be replaced goes to the next one, this many slots at most.
constexpr u32 kSlotTries = 3;
// The Restore window renews its pause every frame; a pause nobody renewed for this long is over.
constexpr u32 kPauseLeaseMs = 3000;

constexpr size_t kReasonCount = size_t(Reason::Manual) + 1;

// ---------------------------------------------------------------- state

int g_interval_min = 10; // coop_autosave_interval: minutes, 0 = off
int g_count = 10; // coop_autosave_count: how many slots rotate

Schedule g_schedule; // the timer
Pause g_pause; // the Restore window is open (suspend)
// Whose slots the host rotates (set_game; "" = the old shared coop_auto_N) and, for that game, the slots whose files could
// not be replaced: not tried again until the session ends or the game changes. The game is chosen by the Lua window before
// a session exists and is NOT dropped at a session's start or end (reset): the same world hosted again keeps its ring.
Ring g_ring;

struct Pending
{
	bool on = false;
	Reason why = Reason::Manual;
	u64 since = 0; // when it was asked for
	u64 busy_since = 0; // when it first met a bad moment (0 = not postponed)
} g_pending;

bool g_saving = false; // inside a save: nothing starts another
// The save of a level change in progress (between level_change_name and level_change_commit): the slot taken (0 = none) and
// the game it belongs to. The game is kept with it: a set_game that comes in between (a Lua callback of the save itself) must
// not send the world of this level change to another game's ring, nor orphan it in coop_auto_tmp.
uint32_t g_level_slot = 0;
std::string g_level_game;

struct Stats
{
	u64 saved[kReasonCount] = {};
	u64 skipped = 0; // the host's level could not be saved when the time came
	u64 failed = 0; // not written, or written but not moved to any slot
	u64 dropped = 0; // requests that found no moment for kRequestLifeMs
	u64 slots_failed = 0; // moves to a slot that failed (the next slot was tried)
} g_stat;

struct Last
{
	std::string name; // "coop_auto_N"
	Reason why = Reason::Manual;
	u64 at_ms = 0; // 0 = nothing yet
} g_last;

const char* reason_name(Reason r)
{
	switch (r)
	{
	case Reason::Timer: return "timer";
	case Reason::Sleep: return "after sleep";
	case Reason::LevelChange: return "level change";
	case Reason::SessionEnd: return "end of the session";
	case Reason::Transfer: return "a map server starts or stops";
	case Reason::Manual: return "manual";
	}
	return "?";
}

// ---------------------------------------------------------------- when

// The host's level can be saved at all: a running level of the host with a living actor, not coming up (precache).
bool can_write()
{
	return mode().decides_world() && g_pGameLevel && g_actor && g_actor->g_Alive() && ai().get_alife() &&
		Device.dwPrecacheFrame == 0;
}

// Not a good moment for a timed or requested save: the world would keep a host who is down or asleep.
bool bad_moment()
{
	return !can_write() || survival::life_of(0) != survival::Life::Alive || rest::state_of(0) == rest::State::Sleeping;
}

// The pause ended (let go, or the window that held it closed): the interval starts afresh and what was asked for during
// the pause is dropped. The host may have loaded a slot: the first frames after that load must not write over one.
void resume(u64 now, const char* why)
{
	g_schedule.last_ms = now;
	g_schedule.busy_since = 0;
	g_pending = Pending();
	::Msg("[coop] autosave resumed (%s): the interval starts afresh", why);
}

// ---------------------------------------------------------------- files

void save_path(string_path& out, LPCSTR stem, LPCSTR ext)
{
	string_path file;
	xr_sprintf(file, "%s%s", stem, ext);
	FS.update_path(out, "$game_saves$", file);
}

// The two files of a save: the engine's .scop and Anomaly's Lua .scoc.
struct Pair
{
	string_path scop;
	string_path scoc;
};

void pair_paths(Pair& p, LPCSTR stem)
{
	save_path(p.scop, stem, SAVE_EXTENSION);
	save_path(p.scoc, stem, ".scoc");
}

bool file_present(LPCSTR path) { return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES; }

// The file index of the saves folder knows only what went through FS: Anomaly's Lua writes the .scoc with io.open, and
// a file moved by the system is not in it. The same rescan as the Lua file_list_open_ex and the console's save list.
void rescan_saves()
{
	FS_Path* p = FS.get_path("$game_saves$");
	p->m_Flags.set(FS_Path::flNeedRescan, TRUE);
	FS.rescan_pathes();
}

// The slots of one game on disk: coop_auto_[<id>_]N.scop in the saves folder and when each was written. The files of other
// games, the old coop_auto_N (when a game is given) and the shared temporary pair are not in it (slots_of_game).
void list_slots(const std::string& game, std::vector<SlotInfo>& out)
{
	rescan_saves();
	FS_FileSet files;
	FS.file_list(files, "$game_saves$", FS_ListFiles | FS_RootOnly, "coop_auto_*" SAVE_EXTENSION);
	std::vector<NamedFile> named;
	for (const FS_File& f : files)
	{
		string_path stem;
		xr_strcpy(stem, f.name.c_str());
		if (char* dot = strext(stem))
			*dot = 0;
		named.push_back({stem, uint64_t(f.time_write)});
	}
	const std::vector<SlotInfo> mine = slots_of_game(named, game);
	out.insert(out.end(), mine.begin(), mine.end());
}

// The slot a save of `game` goes to: a free one, else the oldest, except those that failed before. 0 when every
// place has failed.
uint32_t pick_untried_slot(const std::string& game)
{
	std::vector<SlotInfo> slots;
	list_slots(game, slots);
	return next_slot_skipping(slots, uint32_t(g_count), ring_bad(g_ring, game));
}

// The first slot to try for a new save of `game`. When every place has failed before, all are given another chance.
uint32_t pick_slot(const std::string& game)
{
	uint32_t slot = pick_untried_slot(game);
	if (!slot)
	{
		if (g_ring.game == effective_game(game))
			g_ring.bad_slots.clear();
		slot = pick_untried_slot(game);
	}
	return slot;
}

// Removes a file of ours: the index entry (the .scop went through FS) and whatever is on disk (the .scoc did not). A
// read-only file (an antivirus, a sync client or the player set it) is made writable first, as CFileWriter does.
void remove_file(LPCSTR path)
{
	SetFileAttributesA(path, FILE_ATTRIBUTE_NORMAL);
	FS.file_delete(path);
	DeleteFileA(path);
}

// Moves a finished file to `to` (replacing a file there in the same call). A failure is retried for a while, a virus
// scanner holds a file that was just closed for a moment. (CLocatorAPI::file_rename unlinks the old file first, does not
// say whether the rename worked, and does not see the .scoc at all.)
bool move_over(LPCSTR from, LPCSTR to)
{
	DWORD error = 0;
	for (u32 attempt = 1; attempt <= kMoveTries; ++attempt)
	{
		if (MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
			return true;
		error = GetLastError();
		if (attempt < kMoveTries)
			Sleep(kMoveRetryMs);
	}
	::Msg("! [coop] autosave: cannot move '%s' to '%s' (error %lu)", from, to, error);
	return false;
}

// Writes the data of a closed file to the disk. The M_SAVE_GAME path gives no handle: CFileWriter closes the
// .scop with fclose and Lua closes the .scoc, neither flushes the system cache. Without this a power cut after the
// rename can leave a slot of the right size with the body not written.
void flush_to_disk(LPCSTR path)
{
	HANDLE h = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
	    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (h == INVALID_HANDLE_VALUE)
		return; // held by someone else: the move below still works, only the power-cut guarantee is missing
	FlushFileBuffers(h);
	CloseHandle(h);
}

// ---------------------------------------------------------------- writing

// The M_SAVE_GAME of the join flow (coop_join.cpp host_send_save), update_name 0. CALifeStorageManager::save runs on
// this stack and is done when Send returns: Lua writes the .scoc first (CALifeStorageManager_before_save), then the
// engine the .scop (FS.w_open .. FS.w_close), both closed. There is no thread and no deferred write. (The `save` console
// command would add a .dds screenshot that is taken a frame later, a "Game saved" line on the HUD and the name of the
// save as "last save".)
void send_save(LPCSTR stem)
{
	string_path last_save;
	xr_strcpy(last_save, g_last_saved_game); // save() records every name it writes as the last save
	NET_Packet packet;
	packet.w_begin(M_SAVE_GAME);
	packet.w_stringZ(stem);
	packet.w_u8(0); // keep the host's own current save name
	g_saving = true;
	Level().Send(packet, net_flags(TRUE));
	g_saving = false;
	xr_strcpy(g_last_saved_game, last_save);
}

// What an earlier crash or a failed save left of coop_auto_tmp must not pass for the save that is about to be written
//: a leftover .scoc that Lua could not overwrite would be moved to the new world. false = it cannot be cleared.
bool begin_temp()
{
	Pair tmp;
	pair_paths(tmp, kTempStem);
	remove_file(tmp.scop);
	remove_file(tmp.scoc);
	if (file_present(tmp.scop) || file_present(tmp.scoc))
	{
		::Msg("! [coop] autosave: the leftovers of '%s' cannot be removed, no save now", kTempStem);
		return false;
	}
	return true;
}

// Puts the finished pair `from` in the place of the pair `to` as one change. The old pair is put aside under
// kBackupStem first (the slot is then out of the Restore list), the new one moved in, the old one deleted. Any failure
// puts it all back: `to` holds the old pair or the new one, never one file of each, and `from` is whole again.
bool swap_in(const Pair& from, bool has_scoc, const Pair& to)
{
	Pair aside;
	pair_paths(aside, kBackupStem);
	remove_file(aside.scop);
	remove_file(aside.scoc);

	bool aside_scop = false;
	bool aside_scoc = false;
	auto put_old_back = [&]()
	{
		if (aside_scoc)
			move_over(aside.scoc, to.scoc);
		if (aside_scop)
			move_over(aside.scop, to.scop); // the .scop last: the slot comes back whole
	};

	if (file_present(to.scop))
	{
		if (!move_over(to.scop, aside.scop))
			return false;
		aside_scop = true;
	}
	if (file_present(to.scoc))
	{
		if (!move_over(to.scoc, aside.scoc))
		{
			put_old_back();
			return false;
		}
		aside_scoc = true;
	}
	bool scoc_in = false;
	if (has_scoc)
	{
		if (!move_over(from.scoc, to.scoc))
		{
			put_old_back();
			return false;
		}
		scoc_in = true;
	}
	if (!move_over(from.scop, to.scop))
	{
		if (scoc_in)
			move_over(to.scoc, from.scoc); // the new pair together again, a level change loads from it
		put_old_back();
		return false;
	}
	remove_file(aside.scop);
	remove_file(aside.scoc);
	return true;
}

enum class Commit
{
	Done,
	NotWritten, // coop_auto_tmp is not there: nothing to move
	NotMoved // the finished pair is in coop_auto_tmp, the slot could not take it
};

// coop_auto_tmp holds a finished save: moves it to the slot of `game`.
Commit commit_to(const std::string& game, uint32_t slot)
{
	const std::string name = slot_name(slot, game);
	Pair from, to;
	pair_paths(from, kTempStem);
	pair_paths(to, name.c_str());

	if (FS.file_length(from.scop) < kMinSaveBytes) // -1 = no file
	{
		::Msg("! [coop] autosave: the world was not written to '%s'", from.scop);
		return Commit::NotWritten;
	}

	// When the script storage is off there is no .scoc, and an old one in the slot must not be loaded with this world:
	// swap_in leaves the slot without one.
	const bool has_scoc = file_present(from.scoc);
	if (!has_scoc)
		::Msg("! [coop] autosave: no script part '%s' was written, %s will load without Anomaly's script data", from.scoc,
		    name.c_str());
	flush_to_disk(from.scop);
	if (has_scoc)
		flush_to_disk(from.scoc);

	if (!swap_in(from, has_scoc, to))
		return Commit::NotMoved;
	rescan_saves(); // the index must see the slot (load, FS.exist) and not the temporary files
	xr_strcpy(g_last_saved_game, name.c_str()); // "Continue" goes to the newest world, as after a stock autosave
	return Commit::Done;
}

// The finished save goes to `first`; if its files cannot be replaced (read-only, held by another process), to the next
// slot, a few times. Slots that failed are remembered for the session. Returns the slot, 0 when none took
// it, with `result` saying whether the save is still in coop_auto_tmp.
uint32_t commit_somewhere(const std::string& game, uint32_t first, Commit& result)
{
	uint32_t slot = first;
	result = Commit::NotMoved;
	for (u32 attempt = 0; attempt < kSlotTries && slot; ++attempt)
	{
		result = commit_to(game, slot);
		if (result == Commit::Done)
			return slot;
		if (result == Commit::NotWritten)
			return 0;
		++g_stat.slots_failed;
		::Msg("! [coop] autosave: %s could not be replaced, %s", slot_name(slot, game).c_str(),
		    attempt + 1 < kSlotTries ? "the next slot is tried" : "giving up");
		ring_mark_bad(g_ring, game, slot); // only if `game` is still the ring's game (see g_level_game)
		slot = pick_untried_slot(game);
	}
	return 0;
}

// The host keeps coop_autosave_count slot files of the game: after a save the oldest beyond that go (the rules:
// slots_to_prune). A host that lowered the count drops the surplus with its next save. Only the game's own files are
// listed, so the old coop_auto_N and the slots of other games are never pruned, whatever their number.
void prune_surplus(const std::string& game, uint32_t written)
{
	std::vector<SlotInfo> slots;
	list_slots(game, slots); // with the new slot at its real time
	for (const uint32_t index : slots_to_prune(slots, uint32_t(g_count), written))
	{
		const std::string name = slot_name(index, game);
		for (LPCSTR ext : {SAVE_EXTENSION, ".scoc", ".dds"})
		{
			string_path file;
			save_path(file, name.c_str(), ext);
			remove_file(file);
		}
		::Msg("[coop] autosave: %s removed, the host keeps %d", name.c_str(), g_count);
	}
}

// coop_game_settings.on_autosave, or nil; run protected (the lookup of a script's table may load the script).
// The journal of the world's saves (gamedata\scripts\coop_saves_journal.script, the launcher's chronicle of a world): the script
// could not name this save while it was written, it went through coop_auto_tmp, so the engine tells it the slot and why. A script
// without on_autosave (a mod from before the journal) is told nothing; a Lua error is a line of the log. The save is on disk
// whatever the journal says.
void tell_script(const std::string& name, Reason why)
{
	const auto push = [&name, why](lua_State* L)
	{
		lua_pushlstring(L, name.data(), name.size());
		lua_pushnumber(L, lua_Number(int(why)));
		return 2;
	};
	std::string error;
	if (luafn::call_named(ai().script_engine().lua(), "coop_game_settings", "on_autosave", nullptr, push, 0, [](lua_State*) {}, error) ==
	    luafn::Fail::LuaError)
		::Msg("! [coop] autosave: lua error in coop_game_settings.on_autosave(%s): %s", name.c_str(), error.c_str());
}

// One more save counted: the interval of the timer starts from here, and a request waiting for this save is served.
u32 g_plugin_save_serial = 0;
u32 g_plugin_save_pending = 0;
u64 g_plugin_save_since = 0;

void note_saved(Reason why, const std::string& name, u32 request_id = 0)
{
	const u64 now = mgr().now_ms();
	++g_stat.saved[size_t(why)];
	g_last.name = name;
	g_last.why = why;
	g_last.at_ms = now;
	g_schedule.last_ms = now;
	g_schedule.busy_since = 0;
	g_pending = Pending();
	tell_script(name, why);
	script::plugin_save_result(reason_name(why), name.c_str(), nullptr, why == Reason::SessionEnd, request_id);
}

bool plugin_save_failed(Reason why, const char* error, u32 request_id = 0)
{
	script::plugin_save_result(reason_name(why), nullptr, error, why == Reason::SessionEnd, request_id);
	return false;
}

// Writes a save now. The caller has chosen the moment; the level is checked here.
bool save(Reason why, u32 request_id = 0)
{
	if (g_saving)
		return plugin_save_failed(why, "save_in_progress", request_id);
	if (!can_write())
	{
		++g_stat.skipped;
		::Msg("! [coop] autosave (%s) skipped: the host's level cannot be saved now", reason_name(why));
		return plugin_save_failed(why, "world_not_ready", request_id);
	}
	// A down host is alive for the engine with 1% health; a save then (the end of the session when he quits dead, or a timed one past its postpone)
	// loads him dying: no health, no limbs, the screen black. No save of any reason while the host's character is down:
	// the last good one stays.
	if (survival::life_of(0) != survival::Life::Alive)
	{
		++g_stat.skipped;
		::Msg("[coop] autosave (%s) skipped: the host's character is down (%s), the last save stays", reason_name(why),
		    survival::life_name(survival::life_of(0)));
		return plugin_save_failed(why, "host_not_alive", request_id);
	}
	const u64 started = mgr().now_ms();
	if (!begin_temp())
	{
		++g_stat.failed;
		return plugin_save_failed(why, "temporary_slot_unavailable", request_id);
	}
	// The save belongs to the game that is set now, even if a Lua callback of the save itself sets another one meanwhile.
	const std::string game = g_ring.game;
	const uint32_t first = pick_slot(game);
	send_save(kTempStem);
	Commit result = Commit::NotMoved;
	const uint32_t slot = commit_somewhere(game, first, result);
	if (!slot)
	{
		++g_stat.failed;
		::Msg("! [coop] autosave (%s) failed: %s", reason_name(why),
		    result == Commit::NotWritten ? "the world was not written" : "no slot took it");
		return plugin_save_failed(why, result == Commit::NotWritten ? "world_not_written" : "slot_commit_failed", request_id);
	}
	const std::string name = slot_name(slot, game);
	note_saved(why, name, request_id);
	::Msg("[coop] autosave %s (%s) written in %u ms", name.c_str(), reason_name(why), u32(mgr().now_ms() - started));
	prune_surplus(game, slot);
	return true;
}

// The last save of a host who is done with the world: the session ends or its level closes. At once, whatever the host is
// doing; only a level that cannot be saved at all skips it, and a Restore window that is open (the host may be going back
// to a slot this would overwrite).
void save_at_end(const char* what)
{
	g_pending = Pending(); // the save below covers it
	if (pause_holds(g_pause, mgr().now_ms()))
	{
		::Msg("[coop] autosave at %s skipped: the Restore window is open", what);
		plugin_save_failed(Reason::SessionEnd, "restore_in_progress");
		return;
	}
	if (!can_write())
	{
		::Msg("[coop] autosave at %s skipped: the host has no running level to save", what);
		plugin_save_failed(Reason::SessionEnd, "world_not_ready");
		return;
	}
	save(Reason::SessionEnd);
}

// ---------------------------------------------------------------- console

class CCC_CoopAutosaveNow : public IConsole_Command
{
public:
	CCC_CoopAutosaveNow(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override
	{
		if (!mode().decides_world())
		{
			::Msg("! [coop] coop_autosave_now: only the host of a co-op session writes autosaves");
			return;
		}
		request(Reason::Manual);
		::Msg("[coop] autosave requested: it is written at the next safe frame");
	}
	void Info(TInfo& I) override
	{
		xr_strcpy(I, "host: write an autosave coop_auto_N at the next safe frame (the host's character up and awake)");
	}
};

// ---------------------------------------------------------------- Lua

// coop.autosave.suspend(on) -> bool: the Restore window holds / lets go the pause of the autosaves (see suspend).
// A plain C function: a wrong argument from an addon returns false instead of a luabind overload error, fatal here.
int l_suspend(lua_State* L)
{
	if (lua_type(L, 1) != LUA_TBOOLEAN)
	{
		lua_pushboolean(L, 0);
		return 1;
	}
	suspend(lua_toboolean(L, 1) != 0);
	lua_pushboolean(L, 1);
	return 1;
}

// coop.autosave.set_game(id) -> bool: the ring of the host's autosaves belongs to game `id` (see set_game).
int l_set_game(lua_State* L)
{
	const int type = lua_type(L, 1);
	if (type == LUA_TNONE || type == LUA_TNIL || (type == LUA_TSTRING && lua_objlen(L, 1) == 0))
	{
		lua_pushboolean(L, set_game(std::string()) ? 1 : 0); // on purpose: no game, the old shared ring
		return 1;
	}
	if (type != LUA_TSTRING)
	{
		// Not an id: the same as an invalid one (set_game logs it). No implicit number -> string: send a numeric id as a string.
		lua_pushboolean(L, set_game(std::string("<") + lua_typename(L, type) + ">") ? 1 : 0);
		return 1;
	}
	size_t len = 0;
	const char* s = lua_tolstring(L, 1, &len);
	lua_pushboolean(L, set_game(std::string(s, len)) ? 1 : 0);
	return 1;
}

// coop.autosave.game() -> string: the game whose ring is in use, "" = the old shared one.
int l_game(lua_State* L)
{
	lua_pushstring(L, g_ring.game.c_str());
	return 1;
}

// The game an optional argument names: absent or nil = the game that is set; a string = that namespace ("" = the old one,
// a string that is not a valid id also reads as the old one, like everywhere). `ok` is false for any other type.
std::string game_arg(lua_State* L, int idx, bool& ok)
{
	ok = true;
	const int type = lua_type(L, idx);
	if (type == LUA_TNONE || type == LUA_TNIL)
		return g_ring.game;
	if (type != LUA_TSTRING)
	{
		ok = false;
		return std::string();
	}
	size_t len = 0;
	const char* s = lua_tolstring(L, idx, &len);
	return effective_game(std::string(s, len));
}

// coop.autosave.parse_slot(stem[, id]) -> number | nil: the slot number of a save file name without extension in the ring
// of the game that is set, or of `id`; nil when it is not a slot of that ring. The one rule the engine and Lua share (the
// Restore list must not guess it with a Lua pattern: ids hold '-', which is magic there).
int l_parse_slot(lua_State* L)
{
	bool ok = true;
	const std::string game = game_arg(L, 2, ok);
	uint32_t index = 0;
	if (!ok || lua_type(L, 1) != LUA_TSTRING)
	{
		lua_pushnil(L);
		return 1;
	}
	size_t len = 0;
	const char* s = lua_tolstring(L, 1, &len);
	if (!parse_slot(std::string(s, len), index, game))
	{
		lua_pushnil(L);
		return 1;
	}
	lua_pushnumber(L, lua_Number(index));
	return 1;
}
} // namespace

// ---------------------------------------------------------------- public

void install_server(Session&) {}

void install_client(Endpoint&) {}

void reset()
{
	g_plugin_save_pending = 0;
	g_schedule = Schedule();
	g_schedule.last_ms = mgr().now_ms(); // the interval counts from the start of the session
	g_pause = Pause(); // a pause is never carried over to another session
	// The game stays (set_game is called by the window BEFORE the session starts, and this runs at its start): only what this
	// session learned about the slots of the game is dropped.
	g_ring.bad_slots.clear();
	g_pending = Pending();
	g_saving = false;
	g_level_slot = 0;
	g_level_game.clear();
}

void register_console()
{
	CMD4(CCC_Integer, "coop_autosave_interval", &g_interval_min, 0, 120); // host setting: minutes, 0 = off
	CMD4(CCC_Integer, "coop_autosave_count", &g_count, 1, 50); // host setting: slots that rotate
	CMD1(CCC_CoopAutosaveNow, "coop_autosave_now");
}

void register_lua(lua_State* L)
{
	static const luaL_Reg fns[] = {
		{"suspend", &l_suspend},
		{"set_game", &l_set_game},
		{"game", &l_game},
		{"parse_slot", &l_parse_slot},
		{nullptr, nullptr},
	};
	lua_api::fill(L, "autosave", fns); // coop_script logs a missing coop
}

bool set_game(const std::string& id)
{
	const SetGameResult r = ring_set_game(g_ring, id);
	if (!r.accepted)
		::Msg("! [coop] autosave set_game: '%s' is not a game id (1..%u of a-z 0-9 '-'): the old shared ring coop_auto_N is used",
		    id.substr(0, 64).c_str(), u32(kMaxGameIdLen));
	if (r.changed)
	{
		// Another ring: what the old one learned (bad slots, dropped by ring_set_game) and what was asked of its world
		// (a waiting save request, the interval of the timer) does not carry over. Nothing about the save of a level change in
		// progress: it keeps the game it began in (g_level_game).
		const u64 now = mgr().now_ms();
		g_pending = Pending();
		g_schedule.last_ms = now;
		g_schedule.busy_since = 0;
		::Msg("[coop] autosave: the ring is %s", g_ring.game.empty() ? "the shared coop_auto_N" : ("coop_auto_" + g_ring.game + "_N").c_str());
	}
	return r.accepted;
}

const std::string& game()
{
	return g_ring.game;
}

void suspend(bool on)
{
	if (!mode().decides_world())
		return;
	const u64 now = mgr().now_ms();
	if (on)
	{
		const bool was = pause_holds(g_pause, now);
		pause_hold(g_pause, now, kPauseLeaseMs);
		if (!was)
			::Msg("[coop] autosave paused: the Restore window is open");
	}
	else if (pause_release(g_pause))
	{
		resume(now, "the Restore window let go");
	}
}

void request(Reason r)
{
	if (!mode().decides_world() || g_pending.on) // one save serves every request made before it
		return;
	g_pending.on = true;
	g_pending.why = r;
	g_pending.since = mgr().now_ms();
	g_pending.busy_since = 0;
}

void request_before_transfer()
{
	if (transfer_save_needed(g_last.at_ms, mgr().now_ms()))
		request(Reason::Transfer);
}

u32 request_plugin_save()
{
	if (!mode().decides_world() || g_saving || g_plugin_save_pending || g_plugin_save_serial == 0xffffffffu)
		return 0;
	g_plugin_save_since = mgr().now_ms();
	return g_plugin_save_pending = ++g_plugin_save_serial;
}

void frame()
{
	if (!mode().decides_world())
	{
		g_pending = Pending(); // a client, or no session: nothing to write, nothing to wait for
		return;
	}
	if (g_saving)
		return;
	const u64 now = mgr().now_ms();
	if (pause_lapsed(g_pause, now))
		resume(now, "the Restore window closed"); // nobody renewed the pause: the window was closed
	if (g_plugin_save_pending && now - g_plugin_save_since >= kRequestLifeMs)
	{
		const u32 id = g_plugin_save_pending;
		g_plugin_save_pending = 0;
		plugin_save_failed(Reason::Manual, "request_expired", id);
	}
	if (pause_holds(g_pause, now))
		return; // the host may be picking a slot: nothing is written, no slot is overwritten
	const bool bad = bad_moment();
	if (g_plugin_save_pending && !g_pending.on && !bad)
	{
		const u32 id = g_plugin_save_pending;
		g_plugin_save_pending = 0;
		save(Reason::Manual, id);
		return;
	}

	if (g_pending.on)
	{
		bool go = !bad;
		if (bad)
		{
			if (g_pending.busy_since == 0)
				g_pending.busy_since = now;
			go = now - g_pending.busy_since >= kMaxPostponeMs && can_write(); // postponed long enough: now or never
		}
		else
		{
			g_pending.busy_since = 0;
		}
		if (go)
		{
			const Reason why = g_pending.why;
			g_pending = Pending();
			save(why);
		}
		else if (now - g_pending.since >= kRequestLifeMs)
		{
			++g_stat.dropped;
			::Msg("! [coop] autosave (%s) dropped: no way to save it for %u s", reason_name(g_pending.why),
			    u32(kRequestLifeMs / 1000));
			g_pending = Pending();
		}
		return;
	}

	if (g_interval_min == 0)
	{
		g_schedule.last_ms = now; // switched on again later: a full interval from then, not at once
		g_schedule.busy_since = 0;
		return;
	}
	if (timer_due(g_schedule, now, uint32_t(g_interval_min), bad, kMaxPostponeMs))
		save(Reason::Timer);
}

const char* level_change_name()
{
	if (!mode().decides_world() || g_saving)
		return nullptr;
	// While the Restore window is open every slot may be the one the host is going back to: the stock name is used then,
	// the level change is saved outside the ring.
	if (pause_holds(g_pause, mgr().now_ms()))
	{
		::Msg("[coop] autosave (%s) goes under the stock name: the Restore window is open", reason_name(Reason::LevelChange));
		return nullptr;
	}
	// change_level has the world written to level_change_temp_name() and calls level_change_commit(), which moves it to
	// this slot (or the next one if its files cannot be replaced); the new level is loaded from the slot.
	if (!begin_temp())
		return nullptr; // the stock name: the level change must go on
	static string128 name;
	g_level_game = g_ring.game; // the save belongs to this game from here to level_change_commit
	g_level_slot = pick_slot(g_level_game);
	xr_strcpy(name, slot_name(g_level_slot, g_level_game).c_str());
	return name;
}

const char* level_change_temp_name() { return g_level_slot ? kTempStem : nullptr; }

const char* world_server_level_change_name() { return g_coop_dedicated ? kTempStem : nullptr; }

const char* level_change_commit()
{
	const uint32_t first = g_level_slot;
	const std::string game = g_level_game; // not the ring's game of now: see g_level_game
	g_level_slot = 0;
	g_level_game.clear();
	if (!first)
		return nullptr;
	Commit result = Commit::NotMoved;
	const uint32_t slot = commit_somewhere(game, first, result);
	if (!slot)
	{
		++g_stat.failed;
		if (result == Commit::NotWritten)
		{
			::Msg("! [coop] autosave (%s) failed: the world was not written", reason_name(Reason::LevelChange));
			return nullptr;
		}
		::Msg("! [coop] autosave (%s) failed: no slot took it, the new level loads from %s",
		    reason_name(Reason::LevelChange), kTempStem);
		return kTempStem;
	}
	static string128 name;
	const std::string slot_text = slot_name(slot, game);
	xr_strcpy(name, slot_text.c_str());
	note_saved(Reason::LevelChange, slot_text);
	::Msg("[coop] autosave %s (%s)", name, reason_name(Reason::LevelChange));
	prune_surplus(game, slot);
	return name;
}

void host_on_session_end()
{
	if (g_plugin_save_pending)
	{
		const u32 id = g_plugin_save_pending;
		g_plugin_save_pending = 0;
		script::plugin_save_result(reason_name(Reason::Manual), nullptr, "session_ended", true, id);
	}
	if (!mode().decides_world())
		return;
	save_at_end("the end of the session");
}

void host_on_level_exit()
{
	// A level that closes to open another (a level change, a load, a new game) queues KERNEL:start behind this
	// disconnect (CApplication::OnEvent, the same test as for the main menu): its world is saved by its own path.
	if (!mode().decides_world() || Engine.Event.Peek("KERNEL:start"))
		return;
	save_at_end("the close of the host's level");
}

void print_status()
{
	::Msg("[coop]   autosave: ring %s, %s, keeps %d, saved timer %llu, after sleep %llu, level change %llu, end %llu, transfer %llu, manual %llu; "
	      "skipped %llu, failed %llu, slot moves failed %llu, dropped %llu%s%s",
	    g_ring.game.empty() ? "coop_auto_N (shared)" : ("coop_auto_" + g_ring.game + "_N").c_str(),
	    g_interval_min ? make_string("every %d min", g_interval_min).c_str() : "timer off", g_count,
	    g_stat.saved[size_t(Reason::Timer)], g_stat.saved[size_t(Reason::Sleep)],
	    g_stat.saved[size_t(Reason::LevelChange)], g_stat.saved[size_t(Reason::SessionEnd)], g_stat.saved[size_t(Reason::Transfer)],
	    g_stat.saved[size_t(Reason::Manual)], g_stat.skipped, g_stat.failed, g_stat.slots_failed, g_stat.dropped,
	    g_pending.on ? make_string(", %s save waits", reason_name(g_pending.why)).c_str() : "",
	    pause_holds(g_pause, mgr().now_ms()) ? ", PAUSED (Restore window)" : "");
	if (g_last.at_ms)
		::Msg("[coop]   autosave: last %s (%s) %llu s ago", g_last.name.c_str(), reason_name(g_last.why),
		    (mgr().now_ms() - g_last.at_ms) / 1000);
	if (!g_ring.bad_slots.empty())
	{
		std::string bad;
		for (const uint32_t s : g_ring.bad_slots)
			bad += (bad.empty() ? "" : ", ") + slot_name(s, g_ring.game);
		::Msg("[coop]   autosave: slots that could not be replaced and are skipped: %s", bad.c_str());
	}
}
} // namespace autosave
} // namespace coop
