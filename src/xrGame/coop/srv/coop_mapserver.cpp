#include "stdafx.h"
#include "coop_mapserver.h"
#include "coop_srv_settings.h"
#include "xrCoop/coop_log_keep.h" // the log of the first death of a series
#include "xrCoop/coop_mode_stamp.h"
#include "../coop_autosave.h"
#include "../coop_join.h"
#include "../coop_levels.h"
#include "../coop_manager.h"
#include "../coop_net.h"
#include "../coop_sync.h"
#include "coop_levels_alife.h"
#include "xrCoop/srv/coop_handback_rules.h"
#include "xrCoop/srv/coop_levels_memory.h" // the commit guard
#include "xrCoop/srv/coop_operator.h" // op::redact
#include "xrCoop/srv/coop_session_srv.h"
#include "../coop_script.h"
#include "coop_dedicated.h"

#include "../../../xrEngine/XR_IOConsole.h"
#include "Actor.h"
#include "Actor_Flags.h"
#include "ai_space.h"
#include "CharacterPhysicsSupport.h"
#include "game_graph.h"
#include "Level.h"
#include "PHMovementControl.h"

#include <atomic>
#include <bitset>
#include <cstdio>
#include <map>
#include <memory>
#include <psapi.h>
#include <string>

#pragma comment(lib, "psapi.lib")

// See coop_mapserver.h.

namespace coop
{
namespace levels
{
bool xfer_offline_pending(); // the transfer's offline queue has not passed through the entity flush yet
}

namespace mapserver
{
namespace
{
namespace wire = levels::wire;
namespace handback = levels::handback;

// The server's part of the world server's session (xrCoop/srv/coop_session_srv.h): the bridges of its map servers are issued,
// revoked, asked and told through it, never through the Session class itself (critique H10).
srv::SessionSrv world_part() { return srv::SessionSrv(mgr().session()); }

constexpr u32 kStateEveryMs = 5000; // a map server's report of itself
constexpr u32 kDrainGraceMs = 1000; // it says Stopped this long before the world server gives up on it

// ---------------------------------------------------------------- the host's process

// The copy of the log of a first death (keep_first_crash_log), made on a thread of its own: it waits until the dead process is gone,
// so the log has its last lines, and the world server's frame never waits for the disk. The frame says how it went (tell_copy).
struct LogCopy
{
	enum : int
	{
		kCopying,
		kKept,
		kNotKept,
	};
	u16 level = 0;
	u32 k = 0; // the number of the map server whose log it is
	std::string from, to, folder, stem; // the log, its copy, the copy's folder (logs\old), the log's stem (the older copies pruned)
	HANDLE process = nullptr; // the copy's own handle of the dead process (nullptr: it had ended), closed by the copy
	DWORD error = 0; // why it was not kept
	bool before_exit = false; // the process was still there after the wait: copied all the same
	std::atomic<int> state{kCopying}; // set last, by the copy: from then on the fields above are the frame's to read
};

// A process the world server has ended (TerminateProcess only starts the end), or one whose first death's log is being copied. The
// next start of its number moves that number's log away and needs the memory, so it waits for both (start_held).
struct Gone
{
	u32 k = 0;
	HANDLE process = nullptr; // until it has ended, at most log_keep::kExitWaitMs (sweep_gone)
	u64 since = 0; // when it was ended or died (the session clock)
	std::shared_ptr<LogCopy> copy; // the copy of its log, until the frame has said how it went
	HANDLE thread = nullptr; // the copy's thread (nullptr: the frame made the copy itself)
};

constexpr DWORD kCopyAtEndMs = 2000; // a session's end waits this long at most for the copies still running

struct Server
{
	levels::ServerLife life;
	BridgeLink link; // the session's connection is this process's
	u32 k = 0; // its number: fsgame_ms<k>.ltx, its slice of ids, bridge_peer(k)
	HANDLE process = nullptr;
	u32 epoch = 0; // the world it was started for
	wire::ServerState said = wire::ServerState::Loading;
	wire::MapServerStateMsg last; // its last report
	bool gave_up_told = false;
	log_keep::SeriesLog log; // the log of the first death of its series: the give-up line names it for that series only
	std::shared_ptr<LogCopy> copy; // the copy of that log
	levels::StartWait start_wait; // the clock of its start's wait for the commit (levels::start_room)
	levels::StartRoom start_told = levels::StartRoom::Go; // why its start waits, as last said (once per reason)
};

struct Host
{
	std::map<u16, Server> servers; // by level
	std::vector<PeerId> bridges; // Server::k of those that run (host_bridges)
	std::vector<Gone> gone; // the processes on their way out (end_process) and the copies of first deaths' logs
	HANDLE job = nullptr; // the processes end with this one, however it ends
	u32 started = 0, crashed = 0;
	// The memory guard stops empty map servers when physical memory runs low (levels::memory_low).
	// It also prevents map servers from starting when commit is low (xrCoop/srv/coop_levels_memory.h).
	levels::MemoryLook memory; // the last look, each border with its band
	bool low_memory = false; // levels::short_of_memory(memory)
	u64 memory_at = 0; // the next look
	u64 free_mb = 0, total_mb = 0, commit_mb = 0; // the last look
	u64 commit_bytes = 0; // the last look's commit left, in bytes (levels::start_room)
	u32 made_room = 0; // servers stopped to make room for another level
} g;

constexpr u32 kMemoryEveryMs = 2000;

// ---------------------------------------------------------------- a map server

struct Me
{
	bool parsed = false;
	bool is = false;
	Args args;
	VirtualPeers peers;
	bool ready_said = false;
	bool draining = false;
	u64 drain_since = 0;
	u64 state_at = 0;
	u64 frame_at = 0;
	u64 frame_sum = 0;
	u32 frames = 0;
	u32 frame_max = 0;
	bool quitting = false;
	// who came and who is in since the last frame: the session reports a virtual peer that left after the frame's handlers, and the same
	// player may stand in one table as gone and as new
	std::vector<Visitor> came;
	std::vector<PeerId> in_world;
	std::bitset<kMaxPeerSlots> overflow_reported;
} me;

std::string read_text(const std::string& path)
{
	std::string out;
	if (FILE* f = std::fopen(path.c_str(), "rb"))
	{
		char chunk[4096];
		size_t n;
		while ((n = std::fread(chunk, 1, sizeof(chunk), f)) > 0)
			out.append(chunk, n);
		std::fclose(f);
	}
	return out;
}

bool write_text(const std::string& path, const std::string& text)
{
	FILE* f = std::fopen(path.c_str(), "wb");
	if (!f)
		return false;
	const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
	std::fclose(f);
	return ok;
}

bool file_exists(const std::string& path) { return GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// Where the engine found this process's fsgame (CLocatorAPI searchForFsltx: the working directory, its parent, the exe's folder, its
// parent).
bool find_fsltx(const std::string& name, std::string& found)
{
	const std::string app = Core.ApplicationPath;
	const std::string where[] = {name, "../" + name, app + name, app + "../" + name};
	for (const std::string& path : where)
		if (file_exists(path))
		{
			found = path;
			return true;
		}
	return false;
}

// A vertex of the level for its ghost to stand on.
u16 vertex_of_level(u16 level)
{
	const CGameGraph& gg = ai().game_graph();
	for (u32 v = 0, n = gg.header().vertex_count(); v < n; ++v)
		if (u16(gg.vertex(GameGraph::_GRAPH_ID(v))->level_id()) == level)
			return u16(v);
	return 0xffff;
}

u32 free_number()
{
	for (u32 k = 1; k <= kMaxBridges; ++k)
	{
		bool used = false;
		for (const auto& it : g.servers)
			used = used || it.second.k == k;
		if (!used)
			return k;
	}
	return 0;
}

// A number for a new process: its own, or a free one. None while all kMaxBridges are taken (one is still on its way out after a stop
// to make room): the start waits for it instead of failing, a failed start would count towards giving the level up.
bool has_number(const Server& s) { return s.k != 0 || free_number() != 0; }

// May a new process of this server's number start now? Not while the last process of that number is still on its way out (its
// memory, its open log), nor while the log of its first death is being copied (a new process moves that log away at its start),
// each for a bounded time (sweep_gone, log_keep::copy_holds_start). No failure: the start waits, its players with it.
bool start_held(const Server& s, u64 now)
{
	const u32 k = s.k ? s.k : free_number();
	for (const Gone& d : g.gone)
	{
		const bool copying = d.copy && d.copy->state.load(std::memory_order_acquire) == LogCopy::kCopying;
		if (d.k == k && (d.process || log_keep::copy_holds_start(copying, d.since, now)))
			return true;
	}
	return false;
}

const char* life_name(levels::ServerState state)
{
	switch (state)
	{
	case levels::ServerState::Off: return "off";
	case levels::ServerState::Starting: return "starting";
	case levels::ServerState::Ready: return "ready, empty";
	case levels::ServerState::Serving: return "serving";
	case levels::ServerState::Draining: return "empty";
	case levels::ServerState::Stopping: return "stopping";
	case levels::ServerState::Lost: return "lost";
	}
	return "?";
}

const char* name_of(u16 level)
{
	const char* name = levels::level_name(level);
	return name ? name : "?";
}

// The memory guard: a look every kMemoryEveryMs at the physical memory and the commit left, one line when either turns
// low and one when it is over. The operator's notices, no fault: no '!' after the tag.
void check_memory(u64 now)
{
	if (now < g.memory_at)
		return;
	g.memory_at = now + kMemoryEveryMs;
	MEMORYSTATUSEX m;
	ZeroMemory(&m, sizeof(m));
	m.dwLength = sizeof(m);
	if (!GlobalMemoryStatusEx(&m))
		return; // nothing known: the guard stays as it was
	g.free_mb = m.ullAvailPhys / (1024 * 1024);
	g.total_mb = m.ullTotalPhys / (1024 * 1024);
	g.commit_mb = m.ullAvailPageFile / (1024 * 1024); // what this process may still commit: the commit limit less the PC's commit
	g.commit_bytes = m.ullAvailPageFile;
	const levels::MemoryLook was = g.memory;
	g.memory = levels::look_memory(g.memory, m.ullAvailPhys, m.ullAvailPageFile);
	if (g.memory.phys_low && !was.phys_low)
		::Msg("[coop] map servers: this PC has %llu MB of %llu MB physical memory free (under %llu MB): an empty map server does not "
		      "linger, it stops at once",
		    g.free_mb, g.total_mb, levels::kLowMemoryBytes / (1024 * 1024));
	else if (!g.memory.phys_low && was.phys_low)
		::Msg("[coop] map servers: %llu MB of %llu MB physical memory free again (%llu MB and more)%s", g.free_mb, g.total_mb,
		    levels::kMemoryBackBytes / (1024 * 1024), g.memory.commit_low ? ", the commit is still short" : ": empty map servers linger again");
	if (g.memory.commit_low && !was.commit_low)
		::Msg("[coop] map servers: %llu MB of commit left on this PC (under %llu MB; %llu MB of RAM free): a new map server waits to start "
		      "and an empty one does not linger until %llu MB are left again",
		    g.commit_mb, levels::kCommitFloorBytes / (1024 * 1024), g.free_mb, levels::kCommitBackBytes / (1024 * 1024));
	else if (!g.memory.commit_low && was.commit_low)
		::Msg("[coop] map servers: %llu MB of commit left again (%llu MB and more): map servers start again%s", g.commit_mb,
		    levels::kCommitBackBytes / (1024 * 1024), g.memory.phys_low ? "" : ", empty ones linger again");
	g.low_memory = levels::short_of_memory(g.memory);
}

// The map servers launched and still loading. Their commit comes over their load, so the look does not have it yet
// (levels::start_room counts each as if it had it). Counted when a start asks, so one started earlier in the same pass counts.
u32 starting_now()
{
	u32 n = 0;
	for (const auto& it : g.servers)
		n += it.second.life.state() == levels::ServerState::Starting ? 1u : 0u;
	return n;
}

// Log each reason a map server waits to start once. These are operator notices and use the [coop] tag without '!'.
void tell_wait(u16 level, Server& s, levels::StartRoom room)
{
	if (s.start_told == room)
		return;
	s.start_told = room;
	const u64 map_mb = levels::kMapServerCommitBytes / (1024 * 1024);
	const u64 keep_mb = levels::kCommitHeadroomBytes / (1024 * 1024);
	switch (room)
	{
	case levels::StartRoom::Loading:
		::Msg("[coop] map server of level %u [%s] waits for %u map server(s) still loading: %llu MB of commit left on this PC, each of "
		      "them takes about %llu MB and the world server keeps %llu MB; it starts when they are up, its players wait for it",
		    u32(level), name_of(level), starting_now(), g.commit_mb, map_mb, keep_mb);
		break;
	case levels::StartRoom::Commit:
		::Msg("[coop] map server of level %u [%s] waits: %llu MB of commit left on this PC, a map server takes about %llu MB and the world "
		      "server keeps %llu MB; it starts when %llu MB are left, or after %u s if %llu MB are, its players wait for it",
		    u32(level), name_of(level), g.commit_mb, map_mb, keep_mb, levels::kCommitBackBytes / (1024 * 1024),
		    levels::kCommitWaitMs / 1000, levels::kCommitHardBytes / (1024 * 1024));
		break;
	case levels::StartRoom::HardFloor:
		::Msg("[coop] map server of level %u [%s] still waits after %u s: %llu MB of commit left on this PC, a start would leave it under "
		      "%llu MB; it starts when %llu MB are left: free memory on this PC, its players wait for it",
		    u32(level), name_of(level), u32(s.start_wait.waited_ms() / 1000), g.commit_mb,
		    (levels::kCommitHardBytes - levels::kMapServerCommitBytes) / (1024 * 1024), levels::kCommitBackBytes / (1024 * 1024));
		break;
	default: break;
	}
}

void list_bridges()
{
	g.bridges.clear();
	for (const auto& it : g.servers)
		if (it.second.k && (it.second.process || world_part().bridge_connected(bridge_peer(it.second.k))))
			g.bridges.push_back(bridge_peer(it.second.k));
}

// The fsgame and the appdata of map server k: the host's gamedata and settings, a folder of its own for its log and its saves.
bool prepare_files(u32 k, std::string& fsltx)
{
	std::string found;
	if (!find_fsltx(fsltx_of(Core.Params), found))
	{
		::Msg("! [coop] map server: cannot find this game's fsgame ('%s')", fsltx_of(Core.Params).c_str());
		return false;
	}
	std::string text, dir;
	if (!rewrite_fsgame(read_text(found), k, text, dir))
	{
		::Msg("! [coop] map server: '%s' has no $app_data_root$ line", found.c_str());
		return false;
	}
	fsltx = fsltx_name(found, k);
	if (!write_text(fsltx, text))
	{
		::Msg("! [coop] map server: cannot write '%s'", fsltx.c_str());
		return false;
	}
	string_path root;
	FS.update_path(root, "$app_data_root$", "");
	const std::string mine = sibling_dir(root, appdata_name(k));
	CreateDirectoryA(mine.c_str(), nullptr);
	const std::string user = read_text(std::string(root) + "user.ltx");
	if (!write_text(mine + "user.ltx", map_server_user_ltx(user)))
	{
		::Msg("! [coop] map server: cannot write its user.ltx in '%s'", mine.c_str());
		return false;
	}
	const std::string options = read_text(std::string(root) + "axr_options.ltx");
	if (!options.empty())
		write_text(mine + "axr_options.ltx", options); // the machine's mod settings; the game's own come with the world
	return true;
}

// Ends it, and with it whatever it had open: a process that hangs is of no use to anybody. TerminateProcess only starts the end: the
// process stays in g.gone until it is gone (sweep_gone), and the next start of its number waits for that (start_held).
void end_process(Server& s)
{
	if (!s.process)
		return;
	TerminateProcess(s.process, 1);
	Gone d;
	d.k = s.k;
	d.process = s.process;
	d.since = mgr().now_ms();
	g.gone.push_back(std::move(d));
	s.process = nullptr;
}

bool launch(u16 level, Server& s, u32 epoch)
{
	if (!s.k)
		s.k = free_number();
	Args a;
	a.level = level;
	a.graph = vertex_of_level(level);
	a.port = mgr().session().listen_port();
	if (!s.k || a.graph == 0xffff)
		return false;
	levels::host_reserve_leader_ids(false); // a number over coop_max_map_servers: its slice leaves the world before the world goes to it
	a.token = generate_player_key(); // 128 random bits, BCrypt
	std::string fsltx;
	if (!prepare_files(s.k, fsltx))
		return false;
	world_part().issue_bridge(s.k, a.token);

	char exe[MAX_PATH];
	if (!GetModuleFileNameA(nullptr, exe, MAX_PATH))
		return false;
	std::string line = std::string("\"") + exe + "\" " + command_tail(a, s.k, fsltx);
	STARTUPINFOA si;
	ZeroMemory(&si, sizeof(si));
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi;
	ZeroMemory(&pi, sizeof(pi));
	// MO2's virtual files reach a child by themselves (USVFS hooks CreateProcess)
	if (!CreateProcessA(exe, &line[0], nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
	{
		::Msg("! [coop] map server: cannot start it for level %u: error %lu", u32(level), GetLastError());
		world_part().revoke_bridge(s.k);
		return false;
	}
	CloseHandle(pi.hThread);
	s.process = pi.hProcess;
	s.epoch = epoch;
	s.said = wire::ServerState::Loading;
	s.last = {};
	sync::host_begin_join(bridge_peer(s.k)); // what the world does from now on reaches it after its load
	if (!g.job)
	{
		g.job = CreateJobObjectA(nullptr, nullptr);
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION info;
		ZeroMemory(&info, sizeof(info));
		info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
		if (g.job)
			SetInformationJobObject(g.job, JobObjectExtendedLimitInformation, &info, sizeof(info));
	}
	if (g.job)
		AssignProcessToJobObject(g.job, s.process);
	++g.started;
	::Msg("[coop] map server %u starts for level %u (%s, process %lu)", s.k, u32(level), fsltx.c_str(), pi.dwProcessId);
	return true;
}

// What is left of its connection goes: what it held comes home, and nothing that comes of that connection later counts.
void cut_bridge(Server& s)
{
	const PeerId bridge = bridge_peer(s.k);
	s.link.cut();
	if (world_part().bridge_connected(bridge))
		mgr().session().kick(bridge, RejectReason::Kicked, "this map server is over");
	levels::xfer_host_disconnect(bridge);
	net::host_drop(bridge);
	sync::host_end_join(bridge);
}

// Only players who stood in this world on this level can retain its old online set. Loading arrivals already wait for Ready.
void reset_live_seats(u16 level, const Server& s, handback::Retirement retirement)
{
	const bool same_world = s.epoch == join::host_world_epoch();
	for (const PeerId peer : levels::host_players_on(level))
	{
		const PeerInfo* p = mgr().session().peer(peer);
		const bool live = p && p->state == PeerState::Joined && join::host_player_in_world(join::proxy_of_peer(peer));
		if (handback::reset_seat(retirement, same_world, live) && join::host_rejoin_peer(peer, "st_coop_levels_server_restart"))
			levels::host_player_moves(peer, level); // keep the level reserved, but do not advertise the old seat as live
	}
}

// What the give-up line says of the log of the first death of series `series`: the log kept for that series only.
std::string first_crash_text(const Server& s, u32 series)
{
	if (!s.log.kept_for(series))
		return "none (this series began with a start that failed)";
	const std::string path = s.log.of(series);
	const int copy = s.copy ? s.copy->state.load(std::memory_order_acquire) : int(LogCopy::kKept);
	if (path.empty() || copy == LogCopy::kNotKept)
		return "not kept";
	return copy == LogCopy::kCopying ? path + " (still being copied)" : path;
}

void give_up_on_level(u16 level, Server& s, u32 failures, u32 series)
{
	if (s.gave_up_told)
		return;
	s.gave_up_told = true;
	::Msg("! [coop] level %u [%s] has no map server: its process died %u times in a row, each before %u s of life; no new start, "
	      "its players go to the host's level (a player who goes there later starts a new try); the log of the first death: %s",
	    u32(level), name_of(level), failures, levels::kHealthyRunMs / 1000, first_crash_text(s, series).c_str());
	join::host_rejoin_level(level, "st_coop_levels_server_failed"); // loading arrivals must fall back too
}

// The .log files in `folder`, by name.
std::vector<std::string> log_names(const std::string& folder)
{
	std::vector<std::string> names;
	WIN32_FIND_DATAA fd{};
	const HANDLE h = FindFirstFileA((folder + "\\*.log").c_str(), &fd);
	if (h == INVALID_HANDLE_VALUE)
		return names;
	do
	{
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
			names.push_back(fd.cFileName);
	} while (FindNextFileA(h, &fd));
	FindClose(h);
	return names;
}

// The copy itself (copy_thread, or the frame when no thread could be made): it waits up to `wait_ms` for the dead process to be
// gone, copies, and keeps the newest log_keep::kKeepFirstCrashes copies of that log. It writes nothing to the game's log: the frame
// says how it went (tell_copy).
void run_copy(LogCopy& c, DWORD wait_ms)
{
	if (c.process)
	{
		c.before_exit = WaitForSingleObject(c.process, wait_ms) != WAIT_OBJECT_0;
		CloseHandle(c.process);
		c.process = nullptr;
	}
	if (!CopyFileA(c.from.c_str(), c.to.c_str(), TRUE))
	{
		c.error = GetLastError();
		c.state.store(LogCopy::kNotKept, std::memory_order_release);
		return;
	}
	for (const std::string& n : log_keep::first_crashes_to_prune(log_names(c.folder), c.stem))
		DeleteFileA((c.folder + "\\" + n).c_str());
	c.state.store(LogCopy::kKept, std::memory_order_release);
}

// What the copy's thread is given: the copy, and this module, held while the thread runs (the game may let it go at its end).
struct CopyStart
{
	std::shared_ptr<LogCopy> job;
	HMODULE module = nullptr;
};

DWORD WINAPI copy_thread(LPVOID arg)
{
	HMODULE module = nullptr;
	{
		const std::unique_ptr<CopyStart> start(static_cast<CopyStart*>(arg));
		module = start->module;
		run_copy(*start->job, log_keep::kExitWaitMs);
	}
	FreeLibraryAndExitThread(module, 0);
}

// Starts the copy on a thread of its own and returns the thread's handle. With no thread the frame copies itself, with a short wait
// for the process (one hitch, as the copy always was), and returns nullptr.
HANDLE start_copy(const std::shared_ptr<LogCopy>& job)
{
	HMODULE module = nullptr;
	if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCSTR>(&copy_thread), &module))
	{
		CopyStart* start = new CopyStart{job, module}; // the game's allocator answers null instead of throwing
		const HANDLE thread =
		    start ? CreateThread(nullptr, 64 * 1024, &copy_thread, start, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr) : nullptr;
		if (thread)
			return thread;
		delete start;
		FreeLibrary(module);
	}
	run_copy(*job, log_keep::kExitWaitHereMs);
	return nullptr;
}

// One line for a copy that is done.
void tell_copy(const LogCopy& c)
{
	if (c.state.load(std::memory_order_acquire) == LogCopy::kKept)
		::Msg("[coop] map server %u of level %u [%s]: the log of its first death in a row is kept as %s%s", c.k, u32(c.level),
		    name_of(c.level), c.to.c_str(), c.before_exit ? " (copied before its process had ended: the last lines may be missing)" : "");
	else
		::Msg("[coop] map server %u of level %u [%s]: the log of its first death could not be kept in '%s' (error %lu)", c.k,
		    u32(c.level), name_of(c.level), c.folder.c_str(), c.error);
}

// The processes on their way out and the copies of their logs, each frame of the world server before any start (start_held): a
// process that has ended, or has not within log_keep::kExitWaitMs, is let go; a copy that is done says how it went.
void sweep_gone(u64 now)
{
	for (auto it = g.gone.begin(); it != g.gone.end();)
	{
		Gone& d = *it;
		if (d.process)
		{
			const bool ended = WaitForSingleObject(d.process, 0) == WAIT_OBJECT_0;
			if (ended || now - _min(now, d.since) >= log_keep::kExitWaitMs)
			{
				if (!ended)
					::Msg("[coop] map server %u: its process has not ended %u s after it was ended; the next start of its number goes on",
					    d.k, log_keep::kExitWaitMs / 1000);
				CloseHandle(d.process);
				d.process = nullptr;
			}
		}
		if (d.copy && d.copy->state.load(std::memory_order_acquire) != LogCopy::kCopying)
		{
			tell_copy(*d.copy);
			d.copy.reset();
			if (d.thread)
				CloseHandle(d.thread);
			d.thread = nullptr;
		}
		if (!d.process && !d.copy)
			it = g.gone.erase(it);
		else
			++it;
	}
}

// The death that begins a series: the next start of this number archives the log of the dead process with the others and keeps
// only the newest of them, so a loop of restarts would rotate the evidence of the first death away. Its log is copied aside
// (xrCoop/coop_log_keep.h first_crash_name; a copy, the launcher's report still reads the log where it is) once the process is gone,
// on a thread of its own (run_copy); `dying` is the process being ended, nullptr for one that ended by itself. The name is chosen
// here, so the give-up line of the series can name it. A log that cannot be kept stops nothing: one line says so.
void keep_first_crash_log(u16 level, Server& s, u32 series, HANDLE dying)
{
	s.copy.reset();
	s.log.keep(series, std::string());
	string_path root;
	FS.update_path(root, "$app_data_root$", "");
	// the map server's log: this process's log name under the map server's folder (prepare_files)
	const std::string log = log_keep::rebased(xrLogger::GetLogPath(), root, sibling_dir(root, appdata_name(s.k)));
	const std::string stem = log_keep::stem_of(log);
	WIN32_FILE_ATTRIBUTE_DATA a{};
	if (stem.empty() || !GetFileAttributesExA(log.c_str(), GetFileExInfoStandard, &a) || (a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
	{
		::Msg("[coop] map server %u of level %u [%s]: no log of its first death to keep ('%s')", s.k, u32(level), name_of(level), log.c_str());
		return;
	}
	const std::string folder = log_keep::folder_of(log) + log_keep::kFolder;
	CreateDirectoryA(folder.c_str(), nullptr);
	FILETIME local{};
	SYSTEMTIME st{};
	if (!FileTimeToLocalFileTime(&a.ftLastWriteTime, &local) || !FileTimeToSystemTime(&local, &st))
		GetLocalTime(&st);
	const log_keep::Stamp when{st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond};
	const std::string name = log_keep::free_name(
	    stem, when, [&folder](const std::string& n) { return GetFileAttributesA((folder + "\\" + n).c_str()) != INVALID_FILE_ATTRIBUTES; },
	    log_keep::kFirstCrashTag);
	if (name.empty())
	{
		::Msg("[coop] map server %u of level %u [%s]: the log of its first death could not be kept in '%s' (error %lu)", s.k, u32(level),
		    name_of(level), folder.c_str(), DWORD(ERROR_FILE_EXISTS));
		return;
	}
	const std::shared_ptr<LogCopy> job = std::make_shared<LogCopy>();
	job->level = level;
	job->k = s.k;
	job->from = log;
	job->to = folder + "\\" + name;
	job->folder = folder;
	job->stem = stem;
	// the copy's own handle of the process: the frame lets its own go once the process has ended (sweep_gone)
	if (dying && !DuplicateHandle(GetCurrentProcess(), dying, GetCurrentProcess(), &job->process, SYNCHRONIZE, FALSE, 0))
		job->process = nullptr; // nothing to wait on: copied at once
	s.log.keep(series, job->to);
	s.copy = job;
	// the next start of this number waits for the copy: the entry end_process made for this process, or one for a process that
	// ended by itself
	Gone* d = nullptr;
	for (Gone& e : g.gone)
		if (dying && e.process == dying)
			d = &e;
	if (!d)
	{
		g.gone.emplace_back();
		d = &g.gone.back();
		d->k = s.k;
		d->since = mgr().now_ms();
	}
	d->copy = job;
	d->thread = start_copy(job);
}

// Resolve seats before cutting the bridge or changing its life to Off/Lost. A lost bridge may still have a process.
void retire_bridge(u16 level, Server& s, bool forced = false)
{
	const handback::Retirement retirement = handback::retirement_of(s.life.state(), forced);
	if (retirement == handback::Retirement::None)
		return;
	const bool stopped = retirement == handback::Retirement::Stopped;
	levels::ServerLife next = s.life;
	if (stopped)
		next.stopped();
	else
		next.lost();
	// a death of a series (a stop, or a kill on the way out, is none): the first one keeps its log, each one delays the next start.
	// A process of a world the host has replaced ends by that order: it says nothing of the map in this world.
	const bool own_world = s.epoch == join::host_world_epoch();
	const bool began = own_world && next.series() != s.life.series();
	const bool death = began || (own_world && next.failures() > s.life.failures());
	if (!own_world)
		next.retry_allowed();
	if (next.gave_up() && own_world)
		give_up_on_level(level, s, next.failures(), next.series());
	else
		reset_live_seats(level, s, retirement);
	cut_bridge(s);
	const HANDLE dying = s.process; // the process being ended (nullptr: it ended by itself)
	end_process(s);
	if (began)
		keep_first_crash_log(level, s, next.series(), dying);
	s.life = next;
	levels::host_map_changed();
    if (dedicated::on() && own_world)
    {
        script::queue_callback("coop_plugin_map_retired",
            {script::cb_int(level), script::cb_int(s.epoch),
                script::cb_str(stopped ? "stopped" : "lost")});
    }
	if (!stopped && !forced)
	{
		++g.crashed;
		::Msg("! [coop] map server of level %u is gone: its objects are at their last confirmed state, %u failure(s) in a row", u32(level),
		    s.life.failures());
	}
	if (death && !s.life.gave_up() && s.life.count() > 0)
	{
		// the first death of a series is replaced at once, a further one after levels::restart_backoff_ms
		const u32 pause_s = u32(levels::restart_backoff_ms(s.life.failures()) / 1000);
		string32 next_start = "at once";
		if (pause_s)
			xr_sprintf(next_start, "in %u s", pause_s);
		::Msg("[coop] map server of level %u [%s]: death %u in a row of at most %u (a death before %u s of life counts), its next start "
		      "%s",
		    u32(level), name_of(level), s.life.failures(), levels::kMaxStartFailures, levels::kHealthyRunMs / 1000, next_start);
	}
}

void watch_process(u16 level, Server& s)
{
	if (!s.process || WaitForSingleObject(s.process, 0) != WAIT_OBJECT_0)
		return;
	// What it ended with tells a fault from an order: 1 is the engine's own end after a fatal error, 3 its watchdog after one, and
	// 0xC0000005 and the like a fault nobody caught: a map server that vanishes in its load can leave a log cut in the middle of a line,
	// no dump and nothing in Windows' own log, so the world server says how it ended.
	DWORD code = 0;
	if (GetExitCodeProcess(s.process, &code))
		::Msg("[coop] map server %u: its process ended with code %lu (0x%08lX)", s.k, code, code);
	else
		::Msg("[coop] map server %u: its process ended, the code is not known (error %lu)", s.k, GetLastError());
	CloseHandle(s.process);
	s.process = nullptr;
	retire_bridge(level, s);
}

void send_order(const Server& s, u16 level, wire::MapServerOrderMsg::Order order)
{
	wire::MapServerOrderMsg m;
	m.order = order;
	m.level = level;
	Writer w(4);
	m.write(w);
	mgr().session().send(bridge_peer(s.k), Lane::Reliable, Msg::MapServerOrder, w);
}

void order_stop(u16 level, Server& s, u64 now)
{
	s.life.stopping(now); // hold new arrivals for a replacement, not for the bridge being stopped
	// The map server cannot wait for players to acknowledge switches. Reset any live seats before letting the map server exit.
	reset_live_seats(level, s, handback::Retirement::Stopped);
	send_order(s, level, wire::MapServerOrderMsg::Stop);
	levels::host_map_changed();
}

Server* server_of_bridge(PeerId bridge, u16* level = nullptr)
{
	for (auto& it : g.servers)
		if (it.second.k && bridge_peer(it.second.k) == bridge)
		{
			if (level)
				*level = it.first;
			return &it.second;
		}
	return nullptr;
}

void host_on_bridge_joined(PeerId bridge)
{
	if (Server* s = server_of_bridge(bridge))
		s->link.joined();
	g_mode_stamp.bump(); // a map-server link appeared
	sync::host_begin_join(bridge);
	list_bridges();
	levels::host_map_changed(); // it learns its level's players and the rules from the table
}

void host_on_bridge_left(PeerId bridge, const std::string& reason)
{
	u16 level = wire::kNoLevel;
	Server* s = server_of_bridge(bridge, &level);
	::Msg("[coop] map server %u left: %s", bridge_index(bridge), reason.c_str());
	g_mode_stamp.bump(); // a map-server link is gone
	if (s && s->link.left())
		retire_bridge(level, *s);
	list_bridges();
}

void host_on_state(PeerId from, Reader& r)
{
	wire::MapServerStateMsg m;
	u16 level = wire::kNoLevel;
	Server* s = server_of_bridge(from, &level);
	if (!s || !m.read(r) || m.level != level)
		return;
	s->last = m;
	const wire::ServerState state = wire::ServerState(m.state);
	if (state == s->said)
		return;
	s->said = state;
	switch (state)
	{
	case wire::ServerState::Ready:
    {
        const bool was_ready = host_ready(level);

        s->life.ready();
        levels::xfer_host_connect(from);
        levels::host_map_changed();

        if (dedicated::on() && s->epoch == join::host_world_epoch() &&
            !was_ready && host_ready(level))
        {
            script::queue_callback("coop_plugin_map_ready",
                {script::cb_int(level), script::cb_int(s->epoch)});
        }

        ::Msg("[coop] map server %u leads level %u", s->k, u32(level));
        break;
    }
	case wire::ServerState::Stopped: ::Msg("[coop] map server %u has handed everything over", s->k); break;
	default: break;
	}
}

// ---------------------------------------------------------------- a map server

void say_state(wire::ServerState state)
{
	wire::MapServerStateMsg m;
	m.state = u8(state);
	m.level = me.args.level;
	m.frame_avg_ms = me.frames ? u32(me.frame_sum / me.frames) : 0;
	m.frame_max_ms = me.frame_max;
	m.online = levels::xfer_held();
	PROCESS_MEMORY_COUNTERS_EX mem;
	ZeroMemory(&mem, sizeof(mem));
	mem.cb = sizeof(mem);
	if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem), sizeof(mem)))
		m.mem_mb = u32(mem.PrivateUsage / (1024 * 1024));
	Writer w(24);
	m.write(w);
	net::client_send(Msg::MapServerState, w);
	me.frame_sum = 0;
	me.frames = 0;
	me.frame_max = 0;
}

// A map server has an unplayed actor because stock code requires one per level. AI cannot see or hear it
// (npc_ai::ghost). The actor takes no damage, collides with nothing and sends no stream to players (net::client_send).
// It watches nothing, keeps nothing online (observer_distance, viewers) and occupies no seat.
void server_on_order(PeerId from, Reader& r)
{
	wire::MapServerOrderMsg m;
	if (from != kHostPeer || !is_map_server() || !m.read(r) || m.level != me.args.level)
		return;
	if (m.order == wire::MapServerOrderMsg::Serve || me.draining)
		return;
	me.draining = true;
	me.drain_since = mgr().now_ms();
	say_state(wire::ServerState::Draining);
	::Msg("[coop] map server: the world server wants everything back");
}
} // namespace

void ghost_frame()
{
	PROF_EVENT("coop/coop_mapserver/ghost_frame");
	if (!g_actor)
		return;
	psActorFlags.set(AF_GODMODE, TRUE);
	CActor* a = smart_cast<CActor*>(Level().CurrentEntity());
	if (a && a->getVisible())
	{
		a->setVisible(FALSE);
		if (CCharacterPhysicsSupport* physics = a->character_physics_support())
			if (physics->movement())
				physics->movement()->SetNonInteractive(true);
	}
}

bool parsed_key()
{
	if (!me.parsed)
	{
		me.parsed = true;
		me.is = parse_args(Core.Params, me.args);
		if (ascii::find_key(Core.Params, kKey) && !me.is)
			::Msg("! [coop] map server: the key -coop_mapserver cannot be read: '%s'", op::redact(Core.Params).c_str());
	}
	return me.is;
}

const Args& key() { return me.args; }

void install_server(Session& s)
{
	s.on(Msg::Tunnel, &trunk_host_on_tunnel);
	s.on(Msg::MapServerState, &host_on_state);
	srv::SessionSrv(s).on_bridge_joined(&host_on_bridge_joined);
	srv::SessionSrv(s).on_bridge_left(&host_on_bridge_left);
}

void install_client(Endpoint& e)
{
	e.on(Msg::Tunnel, &trunk_server_on_tunnel);
	e.on(Msg::MapServerOrder, &server_on_order);
}

// levels::frame of the world server's mode (it asks no mode itself)
void host_frame()
{
	PROF_EVENT("coop/coop_mapserver/host_frame");
	const u64 now = mgr().now_ms();
	for (const u16 level : levels::host_map_levels())
		g.servers[level];
	check_memory(now);
	sweep_gone(now); // the processes on their way out and their logs' copies, before any start asks (start_held)
	// Every count first: which map was emptied last (the warm one) is a question about all of them (levels::linger_of). players() is
	// the same again in the loop below, a repeat changes nothing.
	for (auto& it : g.servers)
		it.second.life.players(levels::host_map_players(it.first), now);
	const std::vector<levels::MapSlot> slots = host_slots();
	const u32 linger = u32(_max(0, srv::settings::g_coop_mapserver_linger)) * 1000;
	for (auto it = g.servers.begin(); it != g.servers.end();)
	{
		const u16 level = it->first;
		Server& s = it->second;
		s.life.linger_ms = levels::linger_of(slots, level, linger, g.low_memory);
		s.life.players(levels::host_map_players(level), now);
		watch_process(level, s);
		if (s.life.gave_up())
			give_up_on_level(level, s, s.life.failures(), s.life.series());
		else if (s.life.want_start())
		{
			s.gave_up_told = false;
			// the last process of its number must be gone and its first death's log kept first (start_held: bounded, no failure)
			if (!s.process && world_up() && has_number(s) && !start_held(s, now))
			{
				// Out of commit a process dies, the world server first. The start waits (no failure: it does not count
				// towards giving its level up, as a start that waits for a number) while the servers still loading would take the room, or
				// the commit is low; an empty server, which stops at once while the commit is short, may give it back. A wait for the commit
				// alone ends after levels::kCommitWaitMs unless the start would leave this PC under 0.5 GB (xrCoop/srv/coop_levels_memory.h).
				const levels::StartRoom room = s.start_wait.step(g.memory, g.commit_bytes, starting_now(), now);
				if (!levels::starts(room))
					tell_wait(level, s, room);
				else
				{
					if (room == levels::StartRoom::GoUnsure)
						::Msg("[coop] map server of level %u [%s] starts after %u s of waiting: %llu MB of commit left on this PC, under %llu MB but "
						      "not under %llu MB (a page file Windows manages grows when it is needed; the look cannot see that room)",
						    u32(level), name_of(level), u32(s.start_wait.waited_ms() / 1000), g.commit_mb,
						    levels::kCommitFloorBytes / (1024 * 1024), levels::kCommitHardBytes / (1024 * 1024));
					s.start_told = levels::StartRoom::Go;
					autosave::request_before_transfer(); // requirement 8: written before it can take anything, it needs far longer to start
					s.life.started(now);
					if (!launch(level, s, join::host_world_epoch()))
						s.life.lost();
					list_bridges();
				}
			}
		}
		else if (s.life.want_stop(now))
		{
			switch (s.life.state())
			{
			case levels::ServerState::Starting:
			case levels::ServerState::Stopping:
				::Msg("! [coop] map server %u of level %u does not answer: it is ended", s.k, u32(level));
				retire_bridge(level, s, true);
				break;
			default:
			{
				const u32 empty_s = u32((now - _min(now, s.life.idle_since())) / 1000);
				const u32 pause_s = s.life.linger_ms / 1000;
				order_stop(level, s, now);
				::Msg("[coop] map server %u of level %u [%s]: nobody came back, it goes (empty %u s, its pause %u s%s)", s.k, u32(level),
				    name_of(level), empty_s, pause_s,
				    g.low_memory ? ": low memory" : (s.life.linger_ms < linger ? ": not the map emptied last" : ""));
				break;
			}
			}
		}
		const bool over = s.life.state() == levels::ServerState::Off || s.life.state() == levels::ServerState::Lost;
		if (over && !s.process && s.life.count() == 0)
		{
			world_part().revoke_bridge(s.k);
			it = g.servers.erase(it);
			list_bridges();
			continue;
		}
		++it;
	}
}

bool host_serves(u16 level)
{
	const auto it = g.servers.find(level);
	return it != g.servers.end() && !it->second.life.gave_up() &&
	    (it->second.life.running() || (it->second.life.state() == levels::ServerState::Lost && it->second.life.count() > 0));
}

levels::ServerState host_life_of(u16 level)
{
	const auto it = g.servers.find(level);
	return it == g.servers.end() ? levels::ServerState::Off : it->second.life.state();
}

bool host_ready(u16 level)
{
	const auto it = g.servers.find(level);
	return it != g.servers.end() && handback::ready_for_arrivals(it->second.life.state());
}

bool host_metrics(u16 level, wire::MapServerStateMsg& out)
{
	const auto it = g.servers.find(level);
	if (it == g.servers.end() || bridge_of(level) == kInvalidPeer || it->second.last.level != level)
		return false;
	out = it->second.last;
	return true;
}

bool host_can_serve(u16 level, u32 cap, PeerId for_peer)
{
	const auto it = g.servers.find(level);
	if (it != g.servers.end() && it->second.life.gave_up())
		return false;
	if (host_serves(level))
		return true;
	std::vector<u16> stop;
	if (!levels::room_for_one(host_slots(), cap, stop))
		return false;
	host_stop_for_room(stop, level, for_peer);
	return true;
}

std::vector<levels::MapSlot> host_slots()
{
	std::vector<levels::MapSlot> out;
	for (const auto& it : g.servers)
		out.push_back(levels::slot_of(it.first, it.second.life, levels::host_map_players(it.first)));
	return out;
}

void host_stop_for_room(const std::vector<u16>& stop, u16 for_level, PeerId for_peer)
{
	const u64 now = mgr().now_ms();
	for (const u16 level : stop)
	{
		const auto it = g.servers.find(level);
		if (it == g.servers.end())
			continue;
		Server& s = it->second;
		if (!s.life.idle() || levels::host_map_players(level) != 0)
			continue; // the rules chose an empty one: a server that is not (any more) is not stopped here
		const u32 empty_s = u32((now - _min(now, s.life.idle_since())) / 1000);
		order_stop(level, s, now);
		++g.made_room;
		::Msg("[coop] map server %u of level %u [%s], empty for %u s, stops to make room for level %u [%s], wanted by player #%u", s.k,
		    u32(level), name_of(level), empty_s, u32(for_level), name_of(for_level), for_peer);
	}
	list_bridges();
}

u32 host_running()
{
	u32 n = 0;
	for (const auto& it : g.servers)
		n += it.second.life.running() ? 1u : 0u;
	return n;
}

wire::ServerState host_state_of(u16 level)
{
	if (host_ready(level))
		return wire::ServerState::Ready;
	const auto it = g.servers.find(level);
	if (it != g.servers.end() && it->second.life.state() == levels::ServerState::Stopping)
		return wire::ServerState::Draining;
	return wire::ServerState::Loading;
}

const std::vector<PeerId>& host_bridges() { return g.bridges; }

PeerId bridge_of(u16 level)
{
	const auto it = g.servers.find(level);
	if (it == g.servers.end() || !it->second.k)
		return kInvalidPeer;
	const PeerId bridge = bridge_peer(it->second.k);
	return world_part().bridge_connected(bridge) ? bridge : kInvalidPeer;
}

u16 level_of_bridge(PeerId bridge)
{
	u16 level = wire::kNoLevel;
	server_of_bridge(bridge, &level);
	return level;
}

u32 host_highest_number()
{
	u32 highest = 0;
	for (const auto& it : g.servers)
		highest = _max(highest, it.second.k);
	return highest;
}

void host_world_replaced(u32 epoch)
{
	const u64 now = mgr().now_ms();
	for (auto& it : g.servers)
	{
		Server& s = it.second;
		if (s.epoch == epoch || !s.process)
			continue;
		// its world is gone: it has nothing to hand over. Nothing but a SessionReset reaches a process of another epoch.
		if (s.life.state() == levels::ServerState::Starting)
			retire_bridge(it.first, s, true);
		else
		{
			Writer w(32);
			w.str("the host replaced the world");
			w.u32(epoch);
			mgr().session().send(bridge_peer(s.k), Lane::Reliable, Msg::SessionReset, w);
			s.life.stopping(now);
		}
	}
}

namespace
{
void report_join_overflows()
{
	std::bitset<kMaxPeerSlots> present;
	for (const auto& visitor : me.peers.on())
	{
		const PeerId peer = visitor.first;
		if (peer >= kMaxPeerSlots)
			continue;
		present.set(peer);
		if (!me.overflow_reported.test(peer) && net::host_queue_overflow(peer) && levels::journal_fresh_join(peer, me.args.level))
			me.overflow_reported.set(peer); // retain the incomplete queue until the world drops this seat
	}
	me.overflow_reported &= present;
}
} // namespace

// levels::frame of a map server's mode (it asks no mode itself)
void server_frame()
{
	if (!levels::split())
		return; // its world's Welcome has not said the session's mode yet: nothing of its level runs, its frame times count from there
	PROF_EVENT("coop/coop_mapserver/server_frame");
	const u64 now = mgr().now_ms();
	if (me.frame_at)
	{
		const u32 ms = u32(now - me.frame_at);
		me.frame_sum += ms;
		me.frame_max = _max(me.frame_max, ms);
		++me.frames;
	}
	me.frame_at = now;
	for (const Visitor& v : me.came)
	{
		if (v.peer < kMaxPeerSlots)
			me.overflow_reported.reset(v.peer);
		join::server_player_came(v.peer, v.proxy);
	}
	me.came.clear();
	for (const PeerId peer : me.in_world)
		join::server_player_in_world(peer);
	me.in_world.clear();
	if (world_up())
	{
		ghost_frame();
		report_join_overflows();
	}
	// and once the done-records its replay raised reached its Lua (levels::xfer_replay_heard), so a player
	// that Ready lets in retries an op only after the ledger knows it
	if (!me.ready_said && mgr().is_live_client() && world_up() && !Device.dwPrecacheFrame && levels::xfer_replay_heard())
	{
		me.ready_said = true;
		me.state_at = now;
		say_state(wire::ServerState::Ready);
		::Msg("[coop] map server: level %u is up", u32(me.args.level));
		for (const auto& it : me.peers.on())
			if (it.second.in_world)
				join::server_player_in_world(it.first); // he was there before its world
	}
	else if (me.ready_said && now >= me.state_at + kStateEveryMs)
	{
		me.state_at = now;
		say_state(me.draining ? wire::ServerState::Draining : wire::ServerState::Ready);
	}
	if (!me.draining || !world_up())
		return;
	levels::xfer_hand_back(now);
	const bool drain_deadline = now >= me.drain_since + levels::kStopTimeoutMs - kDrainGraceMs;
	if (handback::may_stop(levels::xfer_held() == 0, drain_deadline, levels::xfer_offline_pending()))
	{
		levels::logic_hand_over(); // the last look, and on the lane of Stopped: the world server has it before it hears that this process left
		say_state(wire::ServerState::Stopped);
		me.draining = false;
		mgr().world_session().hold_connection(0);
		server_session_over();
	}
}

bool server_leads() { return me.ready_said; }

void server_session_over()
{
	if (!me.is || me.quitting)
		return;
	me.quitting = true;
	::Msg("[coop] map server: over");
	Console->Execute("quit");
}

void server_visitor_came(const Visitor& v) { me.came.push_back(v); }
void server_visitor_in_world(PeerId peer) { me.in_world.push_back(peer); }

void reset()
{
	me.peers.clear();
	me.came.clear();
	me.in_world.clear();
	me.overflow_reported.reset();
	me.ready_said = false;
	me.draining = false;
	for (auto& it : g.servers)
		end_process(it.second); // the session is over: its host's process does not leave them behind
	g.servers.clear();
	g.bridges.clear();
	// The copies of first deaths' logs still running get a short wait, so a world server that quits next leaves them whole; the
	// processes are let go (the job object ends them with this one in any case).
	const DWORD began = GetTickCount();
	for (Gone& d : g.gone)
	{
		if (d.thread)
		{
			const DWORD spent = GetTickCount() - began;
			WaitForSingleObject(d.thread, spent < kCopyAtEndMs ? kCopyAtEndMs - spent : 0);
			CloseHandle(d.thread);
		}
		if (d.copy && d.copy->state.load(std::memory_order_acquire) != LogCopy::kCopying)
			tell_copy(*d.copy);
		if (d.process)
			CloseHandle(d.process);
	}
	g.gone.clear();
}

void print_status()
{
	if (mgr().is_host())
	{
		const u32 players = levels::host_map_players_now();
		const u32 cap = srv::settings::map_capacity(players);
		const int ceiling = srv::settings::g_coop_max_map_servers;
		const int linger = srv::settings::g_coop_mapserver_linger;
		if (levels::split())
			::Msg("[coop] levels: map servers cap %u = min(players %u + 1, coop_max_map_servers %d, %u), linger %d s for the map emptied last, "
			      "at most %u s for the others",
			    cap, players, ceiling, u32(kMaxBridges), linger, levels::kColdLingerMs / 1000);
		const u64 now = mgr().now_ms();
		for (const auto& it : g.servers)
		{
			const Server& s = it.second;
			const u32 table = levels::host_map_players(it.first);
			::Msg("[coop] map server %u, level %u [%s]: %s, %u player(s) (%u by the table, on their way included), %u failure(s), frame "
			      "%u/%u ms, %u object(s), %u MB",
			    s.k, u32(it.first), name_of(it.first), life_name(s.life.state()), s.life.count(), table, s.life.failures(),
			    s.last.frame_avg_ms, s.last.frame_max_ms, s.last.online, s.last.mem_mb);
			if (s.life.idle())
			{
				const u64 since = s.life.idle_since();
				const u64 empty_ms = now > since ? now - since : 0;
				const u64 left_ms = s.life.linger_ms > empty_ms ? s.life.linger_ms - empty_ms : 0;
				::Msg("[coop]   empty for %u s (since %llu ms of the session clock), its pause %u s%s: it leaves in %u s", u32(empty_ms / 1000),
				    since, s.life.linger_ms / 1000,
				    g.low_memory ? " (low memory)" :
				                   (s.life.linger_ms < u32(_max(0, linger)) * 1000 ? " (not the map emptied last)" :
				                                                                                       " (the map emptied last)"),
				    u32(left_ms / 1000));
			}
		}
		::Msg("[coop] map servers: %u running of a cap of %u (players %u + 1, coop_max_map_servers %d, at most %u), %u started, %u crashed, "
		      "%u stopped to make room; memory %llu MB free of %llu MB, commit %llu MB left%s%s",
		    host_running(), cap, players, ceiling, kMaxBridges, g.started,
		    g.crashed, g.made_room, g.free_mb, g.total_mb, g.commit_mb, g.low_memory ? ": LOW, empty map servers do not linger" : "",
		    g.memory.commit_low ? ", a map server start waits (commit)" : "");
	}
	else if (is_map_server())
		::Msg("[coop] this process is the map server of level %u, %u player(s) on it", u32(me.args.level), u32(me.peers.on().size()));
}

VirtualPeers& trunk_peers() { return me.peers; }
} // namespace mapserver
} // namespace coop
