#include "stdafx.h"
#include "coop_manager.h"

#include "coop_join.h"
#include "coop_net.h"
#include "coop_sync.h"
#include "coop_script.h"
#include "coop_autosave.h"
#include "xrCoop/coop_mode.h" // the session's mode, the switchboard of the two layers
#include "xrCoop/coop_mode_stamp.h"
#include "xrCoop/srv/coop_operator.h" // the operator's token
#include "coop_hud_text.h" // say_n: the host-silence line
#include "coop_health_ledger.h"
#include "coop_lua_errors.h"
#include "xrCoop/coop_content_rules.h"
#include "xrCoop/coop_hash.h"
#include "xrCoop/coop_link_hold.h"
#include "xrCoop/coop_manifest.h" // the manifest's loose part and its text sizes read ahead
#include "xrCoop/coop_silence_pause.h"
#include "xrCoop/coop_text.h"
#include "srv/coop_dedicated.h"
#include "../../xrCore/raylink_version.h" // build_id names the engine build

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>

string64 g_coop_nick = "";

namespace coop
{
namespace
{
enum class SilenceEnd { HostAnswered, StoppedWaiting };
void host_silence_off(SilenceEnd reason); // below, by Manager::frame
void log_line(const char* line) { ::Msg("%s", line); }

// Silence before a peer is dropped. A process that stops pumping without a hold (crash dialog, hang) is gone after this;
// ENet rounds it up to its next retransmission (10-16 s), so a crashed client does not stay "connected" for long.
constexpr u32 kPeerTimeoutMs = 10000;
// A live client whose host has said nothing (not even an acknowledgement) for kHostSilenceFreezeMs pauses its game and
// shows the seconds left; the host back, it runs on. A client's own silence timeout is kHostSilenceLeaveMs: then
// on_disconnected takes him out of the host's world (join::on_session_lost). The count ends the session itself: ENet lets
// go anywhere up to twice its timeout.
constexpr u32 kHostSilenceFreezeMs = 2000;
constexpr u32 kHostSilenceLeaveMs = 30000;
// How long one loading activity holds the link (re-armed by every load stage and by every frame until this machine plays
// normally again, coop_link_hold.h): the longest single stage we wait for, e.g. the texture upload of a big level on a
// slow disk.
constexpr u32 kLoadHoldMs = link_hold::kLoadHoldMs;

// A crash (FATAL dialog, access violation) must look like silence to the peers at once. Without it a client that crashed
// while loading stays "connected", his character in the world, until the load hold runs out (kLoadHoldMs), and his
// restarted game cannot take his place before. Installed while a session runs (only a session holds the link), in front
// of the handler that was there (the console's cvar dump).
crashhandler* g_next_crash_handler = nullptr;
bool g_crash_hook_exit_registered = false;
// Set by on_crash (any thread), never cleared: no frame and no load stage holds the link after a crash
// (link_hold::FrameState::crashed). The flag only spares the work: the guarantee is the sealed hold
// (Session::seal_connection_hold), since a caller that read the flag just before on_crash still arms.
std::atomic<bool> g_crashed{false};

// Every crash path of xrDebug runs it: FATAL / R_ASSERT (backend, before the crash save), an access violation
// (UnhandledFilter), CHECK_OR_EXIT (do_exit).
void on_crash()
{
	g_crashed.store(true);
	Manager::get().world_session().seal_connection_hold(); // atomics only: fine from any thread, also mid-crash
	if (g_next_crash_handler)
		g_next_crash_handler();
}

// Main thread. Idempotent; leaves alone a handler someone installed after ours.
void set_crash_hook(bool on)
{
	if (on == (Debug.get_crashhandler() == &on_crash))
		return;
	if (on)
	{
		g_next_crash_handler = Debug.get_crashhandler();
		Debug.set_crashhandler(&on_crash);
	}
	else
	{
		Debug.set_crashhandler(g_next_crash_handler);
		g_next_crash_handler = nullptr;
	}
}

// At exit with a session still running: off before Manager (and its Session) is destroyed.
void remove_crash_hook() { set_crash_hook(false); }

// "-key value" from the command line (the key as a whole word, ascii::find_key); false if absent. Value is empty if the
// key has none. Core.Params is lower-cased: the value keeps the letters of the raw command line (a nick, an address).
bool cmd_param(LPCSTR key, xr_string& value)
{
	const char* p = ascii::find_key(Core.Params, key);
	if (!p)
		return false;
	while (*p == ' ')
		++p;
	value.clear();
	if (*p == '-')
		return true;
	const char* start = p;
	while (*p && *p != ' ')
		value.push_back(*p++);
	value = ascii::original_case(Core.Params, GetCommandLineA(), size_t(start - Core.Params), value.c_str()).c_str();
	return true;
}

// Test automation without input devices: flags make an instance host, connect, dump its status and take screenshots on its
// own.
struct AutoStart
{
	bool parsed = false;
	bool host = false;
	u16 host_port = kDefaultPort;
	bool host_done = false;
	xr_string connect;
	u64 next_connect = 0;
	u32 connect_tries = 0;
	bool welcomed = false;
	u32 status_every_s = 0;
	u64 next_status = 0;
	u32 shots_every_s = 0;
	u64 next_shot = 0;
	// The layers' own starts are their boots (coop::boot_layers); when a layer owns this process's sessions, host and connect
	// here stay off
	bool layer_owns = false;
	bool said = false; // the autostart line went to the log
} g_auto;

// Path relative to the game root, lowercase, backslashes.
xr_string relative_to_root(LPCSTR full)
{
	string_path root;
	FS.update_path(root, "$fs_root$", "");
	xr_string f = full, r = root;
	xr_strlwr(f.data());
	xr_strlwr(r.data());
	for (char& c : f) if (c == '/') c = '\\';
	for (char& c : r) if (c == '/') c = '\\';
	if (!r.empty() && f.compare(0, r.size(), r) == 0)
		f.erase(0, r.size());
	return f;
}

// The sizes of the manifest's loose text files, read ahead on reader threads (xrCoop/coop_manifest.h): started by the
// frame that knows this process opens or joins a session (session_ahead), or by the co-op window when it opens
// (Manager::prepare_session), else by the first manifest(); waited for by the first manifest(), stopped at the game's end
// (Manager::app_end) or once the manifest is made. Owned by the main thread.
content::Prebuild g_text_sizes;

// Readers of the text files: the time goes into opening and reading thousands of small files, which runs in parallel;
// half the logical processors, 2 to 8.
unsigned text_readers()
{
	const unsigned half = std::thread::hardware_concurrency() / 2;
	return half < 2 ? 2 : half > 8 ? 8 : half;
}

// A reader thread's priority: background (low CPU and I/O priority) until a session waits for it, so the reads never
// slow the game's own loading.
void text_reader_priority(bool background)
{
	SetThreadPriority(GetCurrentThread(), background ? THREAD_MODE_BACKGROUND_BEGIN : THREAD_MODE_BACKGROUND_END);
}

// Does this process open or join a session by itself: a world server or a map server (the server layer owns its sessions), a
// game started with -coop_host or -coop_connect, a game asked to join through an invite? Only such a process reads the
// manifest's text sizes ahead, from the frame that knows it: every session start builds the manifest (make_config), and a
// game that plays alone never does, so it reads nothing and keeps nothing. A session it opens later from its menu: the co-op
// window starts the readers when it opens (Manager::prepare_session), else manifest() starts them and waits for them there.
bool session_ahead()
{
	return g_auto.layer_owns || g_auto.host || !g_auto.connect.empty();
}

// Starts the readers once per process: from frame() in a process that will open or join a session (session_ahead), from the
// co-op window (Manager::prepare_session), else from the first manifest().
void start_text_sizes()
{
	static bool tried = false;
	if (tried)
		return;
	tried = true;
	if (!FS.path_exist("$game_data$"))
		return; // nothing to read ahead: manifest() reads what it lists
	string_path root;
	FS.update_path(root, "$game_data$", "");
	// The file system's paths are in the ANSI code page; the readers open files by their wide names.
	const int n = MultiByteToWideChar(CP_ACP, 0, root, -1, nullptr, 0);
	if (n <= 1)
		return;
	std::wstring wide(size_t(n), L'\0');
	if (MultiByteToWideChar(CP_ACP, 0, root, -1, wide.data(), n) != n)
		return;
	wide.resize(size_t(n - 1)); // without the terminator
	g_text_sizes.start(std::filesystem::path(std::move(wide)), text_readers(), &text_reader_priority);
}
} // namespace

const char* phase_name(Phase p)
{
	switch (p)
	{
	case Phase::Off: return "off";
	case Phase::Hosting: return "hosting";
	case Phase::Connecting: return "connecting";
	case Phase::Handshaked: return "handshaked";
	case Phase::ReceivingWorld: return "receiving-world";
	case Phase::LoadingWorld: return "loading-world";
	case Phase::Live: return "live";
	}
	return "?";
}

u8 roles_of(Phase p)
{
	if (p == Phase::Off)
		return 0;
	// the session's mode says them; a client before its Welcome (no mode yet) is a client of the world whatever its mode
	const u8 roles = mode().roles();
	return roles ? roles : client_roles();
}

Manager& Manager::get()
{
	static Manager instance;
	return instance;
}

Manager::Manager()
{
	m_session.set_log(&log_line);
	m_session.set_world_gate([this] { return world_state(); }); // messages for a missing world
	// The host player's link, for the life of the process (a session that does not host leaves it alone). Only the
	// messages moved onto it pass (link_enabled): the others take the host's direct paths.
	m_link.set_gate(&link_enabled);
	m_session.attach_local(&m_link);
	install_session_callbacks();
}

// public API: Session components share the manager clock for timeouts and budgets.
u64 Manager::now_ms() const { return GetTickCount64(); }

bool world_up() { return g_pGameLevel && g_pGameLevel->bReady && g_actor && ai().get_alife(); }

bool world_gap() { return g_pGameLevel && !world_up(); }

wgate::World Manager::world_state() const
{
	const bool up = world_up();
	if (m_phase == Phase::Hosting)
		return up ? wgate::World::Up : wgate::World::Hole; // a world comes back: the host builds it
	if (m_phase == Phase::Live)
		return up ? wgate::World::Up : wgate::World::Absent; // its level is gone: it joins again from the host's save
	if (m_phase == Phase::ReceivingWorld || m_phase == Phase::LoadingWorld)
		return wgate::World::Joining;
	return wgate::World::Absent;
}

void Manager::set_phase(Phase p)
{
	if (p == Phase::ReceivingWorld)
		m_session.begin_world_join();
	if (p == m_phase)
		return;
	::Msg("[coop] phase %s -> %s", phase_name(m_phase), phase_name(p));
	m_phase = p;
	if (p == Phase::Live)
		m_live_since_ms = now_ms(); // the first stretch of play holds the link (link_hold::kSettleMs)
	if (p == Phase::Off)
	{
		reset_mode(); // the session's mode goes with it; none until the next start
		// Every end of a session (stop, a disconnect, a refusal) comes here, and frame() steps the host's silence only
		// before Off: a pause still taken would hold the device until a later session's first frame.
		host_silence_off(SilenceEnd::StoppedWaiting);
	}
	m_roles = roles_of(p);
	g_mode_stamp.bump(); // the session's phase and this process's roles (and at Off its mode)
	set_crash_hook(p != Phase::Off); // a crash releases the link hold
	if (p != Phase::Off && !g_crash_hook_exit_registered)
	{
		g_crash_hook_exit_registered = true;
		std::atexit(&remove_crash_hook); // registered after Manager's construction: runs before its destructor
	}
	// A session world never stands still. A pause from before the session (new game, menu) is lifted
	// when this machine starts hosting or enters the world; in the session CanBePaused() refuses new ones.
	if ((p == Phase::Hosting || p == Phase::Live) && Device.Paused())
		Device.Pause(FALSE, TRUE, TRUE, "coop_session");
}

const char* Manager::build_id()
{
	// Same exe on both sides is the supported setup; engine build + protocol + compile stamp identify it
	// (engine version, "p" protocol, compile date and time: the build mismatch refusal shows both sides' ids).
	static string128 id = "";
	if (!id[0])
		xr_sprintf(id, "%s p%u %s %s", RAYLINK_ENGINE_VERSION, kProtocolVersion, __DATE__, __TIME__);
	return id;
}

const char* Manager::nick() const
{
	if (g_coop_nick[0])
		return g_coop_nick;
	return Core.UserName;
}

const PlayerKey& Manager::player_key()
{
	if (m_key_loaded)
		return m_key;

	string_path fn;
	FS.update_path(fn, "$app_data_root$", "coop_player.key");
	bool ok = false;
	if (FILE* f = std::fopen(fn, "rb"))
	{
		ok = std::fread(m_key.data(), 1, m_key.size(), f) == m_key.size();
		std::fclose(f);
	}
	if (!ok)
	{
		m_key = generate_player_key();
		if (FILE* f = std::fopen(fn, "wb"))
		{
			std::fwrite(m_key.data(), 1, m_key.size(), f);
			std::fclose(f);
			::Msg("[coop] new player key created: %s (id %08x)", fn, player_key_hash(m_key));
		}
		else
			::Msg("! [coop] cannot write player key %s, using a temporary one", fn);
	}
	m_key_loaded = true;
	return m_key;
}

namespace
{
std::vector<std::string> read_content_declarations(ContentRules& rules)
{
	std::vector<std::string> files, names;
	if (auto* list = FS.file_list_open("$game_config$", FS_ListFiles | FS_RootOnly))
	{
		for (const char* file : *list)
		{
			if (file && content_declaration_file(std::string("configs\\") + file))
			{
				files.push_back(ascii::lowered(file));
			}
		}
		FS.file_list_close(list);
	}
	std::sort(files.begin(), files.end());
	for (const auto& file : files)
	{
		IReader* reader = FS.r_open("$game_config$", file.c_str());
		if (!reader)
		{
			::Msg("! [coop] content declaration %s: cannot open", file.c_str());
			continue;
		}
		const auto length = size_t(reader->length());
		const char* data = length ? static_cast<const char*>(reader->pointer()) : "";
		auto declaration = parse_declaration(std::string_view(data, length));
		FS.r_close(reader);
		auto combined = union_rules(rules, declaration.rules);
		constexpr size_t max_own = ContentRules::kMaxPatterns - ContentRules::kMaxPeerPatterns;
		if (combined.local.size() > max_own || combined.check.size() > max_own)
		{
			::Msg("! [coop] content declaration %s: skipped, the declarations exceed %zu patterns", file.c_str(), max_own);
			continue;
		}
		for (const auto& refused : declaration.refused)
		{
			const size_t why = refused.rfind(": ");
			::Msg("! [coop] content declaration %s: refused '%.*s': %s", file.c_str(), int(why), refused.c_str(),
				refused.c_str() + why + 2);
		}
		rules = std::move(combined);
		names.push_back(declaration.name.empty() ? file : declaration.name);
	}
	return names;
}
} // namespace

const Manifest& Manager::manifest()
{
	if (m_manifest_ready)
		return m_manifest;

	m_manifest.clear();
	// Archives: db\*.db* and db\mods\*.
	for (const auto& a : FS.m_archives)
	{
		ManifestEntry e;
		e.path = relative_to_root(a.path.c_str()).c_str();
		e.hash = content::size_hash(a.size);
		m_manifest.push_back(std::move(e));
	}
	// Loose files in gamedata (addons). Name + size: cheap and catches different versions. A text file counts its size
	// without CR (content::loose_entry): read ahead by the readers when its record is still current, else here, once per
	// process.
	CTimer timer;
	timer.Start();
	start_text_sizes(); // nothing started them (a start in its first frame, a session not chosen in the co-op window): now
	const char* readers = !g_text_sizes.started() ? "not started" : g_text_sizes.ready() ? "done" : "still reading";
	const content::TextRecords& ahead = g_text_sizes.wait();
	const u32 wait_ms = timer.GetElapsed_ms();
	FS_FileSet files;
	FS.file_list(files, "$game_data$", FS_ListFiles);
	const u32 list_ms = timer.GetElapsed_ms() - wait_ms;
	const auto read_now = [](const std::string& name, long& size) {
		if (IReader* text = FS.r_open("$game_data$", name.c_str()))
		{
			size = long(manifest_lf_size(static_cast<const uint8_t*>(text->pointer()), size_t(text->length())));
			FS.r_close(text);
		}
	};
	const auto names = read_content_declarations(m_content_rules);
	size_t loose = 0, local = 0;
	content::TextCounts counts;
	for (const FS_File& f : files)
	{
		if (f.attrib & FS_File::flVFS)
			continue;
		ManifestEntry e;
		if (content::loose_entry(f.name.c_str(), f.size, ahead, read_now, e, counts))
		{
			++loose;
			if (content_local(m_content_rules, f.name.c_str()))
			{
				++local;
			}
			m_manifest.push_back(std::move(e));
		}
	}
	std::string titles;
	for (const auto& name : names)
	{
		if (!titles.empty())
		{
			titles += ", ";
		}
		titles += name;
	}
	::Msg("[coop] content declarations: %zu (%s): %zu local / %zu check patterns; %zu of %zu loose files are not compared",
		names.size(), titles.c_str(), m_content_rules.local.size(), m_content_rules.check.size(), local, loose);
	m_manifest_ready = true;
	::Msg("[coop] content manifest: %u entries, fingerprint %016llx, %u ms", (u32)m_manifest.size(),
	    manifest_fingerprint(m_manifest), timer.GetElapsed_ms());
	const content::Prebuild::Stats& st = g_text_sizes.stats();
	::Msg("[coop] content manifest text sizes: %u read ahead, %u read now; readers %s, waited %u ms (check %u ms), list "
	      "%u ms; the readers' walk %u ms, read %u ms, %u files, %u changed since",
	    counts.recorded, counts.read_now, readers, wait_ms, st.check_ms, list_ms, st.walk_ms, st.read_ms, st.recorded,
	    st.stale);
	if (st.failed)
		::Msg("[coop] content manifest text sizes: the readers did not run in full (no thread or no memory on this PC); the "
		      "files they left were read now, the manifest is the same");
	g_text_sizes.stop(); // the manifest is kept for the process: the records are not needed again
	return m_manifest;
}

// The co-op window is open: a host or a join chosen there has no key on the command line, so frame() cannot know it comes. The
// readers start now at background priority and the session's manifest() finds them done or nearly. Once per process (a manifest
// already made started them before, so this does nothing then).
void Manager::prepare_session()
{
	start_text_sizes();
}

SessionConfig Manager::make_config(u16 port)
{
	SessionConfig cfg;
	cfg.port = port;
	cfg.build_id = build_id();
	cfg.manifest = manifest();
	cfg.content_rules = m_content_rules;
	cfg.key = player_key();
	cfg.nick = nick();
	// A level load does not pump the network for tens of seconds: on_blocking_work() holds the link meanwhile.
	cfg.peer_timeout_ms = kPeerTimeoutMs;
	cfg.connect_timeout_ms = 15000;
	return cfg;
}

void Manager::install_session_callbacks()
{
	m_session.on_peer_joined = [](const PeerInfo& p)
	{
		g_mode_stamp.bump(); // a peer of the session: where / decider of him and the facade's player answers
		script::note_peer_joined(p.id);
		::Msg("[coop] player joined: #%u '%s' %s", p.id, p.nick.c_str(), p.address.c_str());
		if (dedicated::on() && net::host() && p.connection_id != 0)
		{
			const std::string connection = std::to_string(p.connection_id);
			script::queue_callback("coop_plugin_peer_connected", {script::cb_int(p.id), script::cb_str(p.nick.c_str()),
			    script::cb_str(connection.c_str())});
		}
	};
	m_session.on_peer_left = [](PeerId id, const std::string& reason)
	{
		g_mode_stamp.bump();
		script::note_peer_left(id);
		::Msg("[coop] player left: #%u (%s)", id, reason.c_str());
		sync::on_peer_left(id);
		if (net::host())
			join::on_peer_left(id);
		else
			diag::arm_destroyed_object_stacks(); // his avatar leaves this world too
	};
	m_session.on_player_connection_closed = [](PeerId id, u64 connection_id)
	{
		if (dedicated::on() && net::host())
		{
			const std::string connection = std::to_string(connection_id);
			script::queue_callback("coop_plugin_peer_disconnected", {script::cb_int(id), script::cb_str(connection.c_str())});
		}
	};
	// The world server's operator lines go to its console from its mode's install.
	install_world_callbacks(m_session);
	install_world_callbacks(m_world);
	m_world.on_peer_joined = nullptr; // a map server's players are its level's, from the host's table
	m_world.on_peer_left = nullptr;
	m_world.set_log(&log_line);
	m_world.set_world_gate([this] { return world_state(); });


	// What the modules set up once per process (settings, the route and call-gate tables); the handler tables are installed
	// by the session's mode when a session starts (enter_mode).
	sync::init();
}

void Manager::install_world_callbacks(Session& session)
{
	session.on_welcome = [this, &session](const WelcomeMsg& w)
	{
		// the session's mode is known from here on (Session::session_mode)
		::Msg("[coop] accepted by host '%s' as #%u, session %s", w.host_nick.c_str(), w.slot, session_mode_name(w.mode));
		if (&session == &m_session) // the own session's Welcome starts a mode; a map server's bridge (m_world) does not
			enter_mode_of_welcome(w.mode); // before any game message of the session (a map server's mode came with its start)
		set_phase(Phase::Handshaked);
		join::on_welcome(w);
	};
	session.on_rejected = [this](const RejectMsg& r, const ManifestDiff& diff)
	{
		if (r.reason == RejectReason::Malformed)
			::Msg("! [coop] host rejected a malformed handshake: %s", r.text.c_str());
		else
			::Msg("[coop] host refused: %s: %s", reject_reason_name(r.reason), r.text.c_str());
		if (r.reason == RejectReason::ContentMismatch)
		{
			if (!r.rules.local.empty())
			{
				::Msg("[coop] compared without %zu local patterns of the declarations", r.rules.local.size());
			}
			::Msg("[coop] mod list differs: %u missing here, %u extra here, %u different",
			    (u32)diff.missing_here.size(), (u32)diff.extra_here.size(), (u32)diff.differ.size());
			for (const auto& s : diff.missing_here) ::Msg("  missing here: %s", s.c_str());
			for (const auto& s : diff.extra_here) ::Msg("  extra here:   %s", s.c_str());
			for (const auto& s : diff.differ) ::Msg("  different:    %s", s.c_str());
		}
		// -coop_connect retries only what changes by itself (the host still loading, a lost answer). Anything else
		// refuses every retry and pops the refusal window again every few seconds.
		if (r.reason != RejectReason::HostNotReady && r.reason != RejectReason::Timeout && !g_auto.connect.empty())
		{
			::Msg("[coop] autostart: no more connection attempts after this refusal");
			g_auto.connect.clear();
		}
		script::on_rejected(r.reason, r.text.c_str(), diff); // the refusal window
		join::on_session_lost(r.text.c_str());
		Mode& was = mode(); // set_phase(Off) puts none back
		set_phase(Phase::Off);
		was.session_over(); // a map server has no menu to go back to
	};
	session.on_disconnected = [this, &session](const std::string& reason)
	{
		const std::string& end_code = session.end_code();
		if (end_code == reject_reason_name(RejectReason::Kicked))
			g_auto.connect.clear(); // an explicit kick needs a new, manual connection
		if (end_code == kEndHostLeft)
			::Msg("[coop] the host closed the session: %s", reason.c_str());
		else
			::Msg("! [coop] disconnected: %s", reason.c_str());
		script::on_session_end(reason.c_str(), end_code.c_str()); // the last error in the co-op window
		join::on_session_lost(reason.c_str());
		sync::reset();
		Mode& was = mode(); // set_phase(Off) puts none back
		set_phase(Phase::Off);
		was.session_over(); // a map server without its host's process is nobody's
	};
	session.on_chat = [](PeerId from, const std::string& text)
	{
		const PeerInfo* p = mgr().session().peer(from);
		const char* who = p ? p->nick.c_str() : (from == kHostPeer ? "host" : "?");
		::Msg("[coop] <%s> %s", who, text.c_str());
		script::on_chat(who, text.c_str(), from); // HUD line (coop_main.on_chat); the sender's peer, not only his nick
	};

	if (&session == &m_session)
	{
		session.on_chat_command = [](PeerId from, const std::string& text)
		{
			if (!dedicated::on() || !net::host() || from == kHostPeer || from >= kMaxPeerSlots || text.size() < 2 || text.front() != '/')
				return false;

			const size_t separator = text.find(' ');
			const std::string name = text.substr(1, separator == std::string::npos ? std::string::npos : separator - 1);
			bool operator_only = false;
			const u32 token = script::plugin_command_token(name, operator_only);
			if (token == 0)
				return false;
			const PeerInfo* sender = mgr().session().peer(from);
			if (!sender || (operator_only && !sender->host_rights))
				return true;

			const u64 generation = join::join_generation(from);
			if (generation != 0)
			{
				const std::string args = separator == std::string::npos ? std::string() : text.substr(separator + 1);
				script::queue_callback("coop_plugin_command", {script::cb_int(from), script::cb_int(generation),
				    script::cb_str(name.c_str()), script::cb_str(args.c_str()), script::cb_int(token),
				    script::cb_str(std::to_string(sender->connection_id).c_str())});
			}
			return true;
		};
	}
	session.on_blob_progress = [](PeerId from, u32 id, u32 kind, u64 done, u64 total)
	{
		join::on_blob_progress(from, id, kind, done, total);
	};
	session.on_blob_complete = [](PeerId from, u32 id, u32 kind, std::vector<u8>& data)
	{
		join::on_blob_complete(from, id, kind, data);
	};
}

bool Manager::enter_mode(Mode* m)
{
	if (!m)
	{
		::Msg("! [coop] mode: no layer has a mode for this start");
		return false;
	}
	if (!install_mode(*m))
		return false;
	g_mode_stamp.bump(); // the session's mode answers from here on
	::Msg("[coop] mode: %s", m->name());
	m_session.clear_handlers();
	m_world.clear_handlers();
	m_link.clear_handlers();
	ModeTables tables{m_session, m_world, m_link};
	m->install(tables);
	return true;
}

void Manager::install_client_tables()
{
	m_session.clear_handlers();
	m_world.clear_handlers();
	m_link.clear_handlers();
	// a remote client (player and mirror): the client's handlers on the session connected to the host
	join::install_client(m_session);
	sync::install_client(m_session);
}

void Manager::enter_mode_of_welcome(SessionMode said)
{
	Mode* m = mode_for(Entry::Client, said);
	if (!m)
	{
		::Msg("! [coop] mode: the Welcome's mode %s is no mode of this game", session_mode_name(said));
		return;
	}
	if (!install_mode(*m))
		return;
	g_mode_stamp.bump(); // the Welcome's mode answers from here on
	::Msg("[coop] mode: %s", m->name());
	ModeTables tables{m_session, m_world, m_link};
	m->install(tables); // a client's mode adds no table: the Core's are there from its start
}

bool Manager::start_host(u16 port)
{
	if (active())
	{
		::Msg("! [coop] already in a session (%s), use coop_disconnect first", phase_name(m_phase));
		return false;
	}
	if (!join::host_can_start())
		return false;

	// the co-op host, or the world server (its own keys: the server layer takes the start); the mode installs its tables
	Mode* m = mode_for(Entry::Host, SessionMode::None);
	if (!enter_mode(m))
		return false;
	std::string err;
	SessionConfig cfg = make_config(port);
	m->configure(cfg); // whether its seat plays, the Welcome's mode; the world server's operator token
	if (!m_session.host(cfg, &err))
	{
		::Msg("! [coop] cannot host on port %u: %s", port, err.c_str());
		reset_mode();
		g_mode_stamp.bump(); // the start failed: none answers again
		return false;
	}
	set_phase(Phase::Hosting);
	join::on_host_started();
	sync::on_session_started();

	if (dedicated::on())
	{
		script::clear_plugin_chat_history();
		script::clear_plugin_commands();
		script::queue_callback("coop_plugin_session_started", {});
	}

	return true;
}

bool Manager::start_client(const char* address, u16 port)
{
	if (active())
	{
		::Msg("! [coop] already in a session (%s), use coop_disconnect first", phase_name(m_phase));
		return false;
	}
	install_client_tables(); // its mode comes with the Welcome
	std::string err;
	SessionConfig cfg = make_config(port);
	cfg.peer_timeout_ms = kHostSilenceLeaveMs; // the client waits for a silent host this long (frozen meanwhile)
	// The creator's game presents the token of its own world server. Only to this PC: a token is worth nothing anywhere else,
	// and no other host has to see it.
	op::Token operator_token;
	// This PC is a literal 127.a.b.c and nothing else (op::loopback_literal: "127.0.0.1.evil.example" is another machine). The
	// token is this process's own key -coop_operator (a launcher, a test): the game starts no world server of its own, the
	// server comes only from the launcher.
	const bool own_key = address && op::loopback_literal(address) && op::find_token(Core.Params, operator_token);
	if (own_key)
		cfg.hello_token = operator_token;
	SecureZeroMemory(operator_token.data(), operator_token.size()); // the copy on this stack; the session keeps its own for the Hello
	if (!m_session.connect(cfg, address, port, &err))
	{
		::Msg("! [coop] cannot connect to %s:%u: %s", address, port, err.c_str());
		return false;
	}
	set_phase(Phase::Connecting);
	::Msg("[coop] connecting to %s:%u as '%s'", address, port, nick());
	return true;
}

bool Manager::start_map_server(u16 port, const std::array<u8, kHelloTokenSize>& token)
{
	if (active())
		return false;
	Mode* m = mode_for(Entry::MapServer, SessionMode::Server); // the server layer's map server
	if (!enter_mode(m))
		return false;
	m_map_server = true;
	std::string err;
	SessionConfig cfg = make_config(port);
	cfg.peer_timeout_ms = kHostSilenceLeaveMs;
	m->configure(cfg); // the host's process may be loading its own new world: a long connect timeout
	cfg.hello_role = kHelloRoleMapServer;
	cfg.hello_token = token;
	// The map server's mode made the next host() of m_session its level's, carried by m_world (its install: srv::SessionSrv).
	if (!m_world.connect(cfg, "127.0.0.1", port, &err) || !m_session.host(cfg, &err))
	{
		::Msg("! [coop] map server: cannot connect to the host's process on port %u: %s", port, err.c_str());
		m_map_server = false;
		reset_mode();
		g_mode_stamp.bump(); // the start failed: none answers again
		return false;
	}
	set_phase(Phase::Connecting);
	::Msg("[coop] map server: connecting to the host's process on port %u", port);
	return true;
}

void Manager::stop(const char* reason)
{
	g_auto.connect.clear(); // leaving is meant: autostart does not go back
	if (!active())
		return;

    if (dedicated::on() && net::host())
        {
            const auto result = script::call_now("coop_srv_plugins","on_session_stopping",[](lua_State* L, const void* context) -> int{
                    const char* text = static_cast<const char*>(context);
                    lua_pushstring(L, text ? text : "");
                    return 1;
                },reason);

            if (result != script::CallResult::Done)
                ::Msg("! [coop] plugin session shutdown callback was not delivered");
        }
	autosave::host_on_session_end(); // the host's last world save of the session, while the level still runs
	m_session.shutdown(reason);
	if (dedicated::on())
	{
		script::clear_plugin_chat_history();
		script::clear_plugin_commands();
		script::clear_plugin_rewards();
	}
	if (m_map_server)
		m_world.shutdown(reason);
	script::on_session_end(reason); // the last error in the co-op window
	join::on_session_lost(reason);
	sync::reset();
	set_phase(Phase::Off);
}

void Manager::send_chat(const char* text)
{
	if (!m_session.is_active())
	{
		::Msg("! [coop] not in a session");
		return;
	}
	m_session.send_chat(text);
	::Msg("[coop] <%s> %s", nick(), text);
	script::on_chat(nick(), text, self()); // our own line in the HUD too
}

void Manager::set_netsim(const NetSim& sim)
{
	m_session.set_netsim(sim);
	if (sim.enabled())
		::Msg("[coop] netsim: lag %u ms, jitter %u ms, loss %.1f%%", sim.lag_ms, sim.jitter_ms, sim.loss * 100.f);
	else
		::Msg("[coop] netsim off");
}

void Manager::autostart()
{
	if (!g_auto.parsed)
	{
		g_auto.parsed = true;
		xr_string v;
		if (cmd_param("-coop_nick", v) && !v.empty())
			xr_strcpy(g_coop_nick, v.c_str());
		if (cmd_param("-coop_host", v))
		{
			g_auto.host = true;
			if (!v.empty())
				g_auto.host_port = (u16)atoi(v.c_str());
		}
		if (cmd_param("-coop_connect", v))
			g_auto.connect = v;
		if (cmd_param("-coop_autostatus", v))
			g_auto.status_every_s = (u32)atoi(v.c_str());
		if (cmd_param("-coop_shots", v))
			g_auto.shots_every_s = (u32)atoi(v.c_str());
	}
	// the layers' boots (coop_mode.cpp): each reads its own keys once and makes its own starts
	if (boot_layers() && !g_auto.layer_owns)
	{
		g_auto.layer_owns = true;
		g_auto.host = false;
		g_auto.connect.clear();
	}
	if (!g_auto.said)
	{
		g_auto.said = true;
		if (g_auto.host || !g_auto.connect.empty())
			::Msg("[coop] autostart: host=%d port=%u connect='%s' status=%us shots=%us", g_auto.host, g_auto.host_port,
			      g_auto.connect.c_str(), g_auto.status_every_s, g_auto.shots_every_s);
	}
	const u64 now = now_ms();
	const bool level_ready = g_pGameLevel && g_actor && !Device.dwPrecacheFrame && ai().get_alife();

	// an address a layer was asked to join from outside the game (the co-op's invite), before a session as during one, into
	// the retries below
	std::string invite, via;
	if (layer_join_request(invite, via))
	{
		if (!active() || g_auto.connect != invite.c_str()) // the same invite again, while in that game, changes nothing
		{
			::Msg("[coop] %s accepted: joining the host through it", via.c_str());
			if (active())
			{
				script::note_user_stop(); // the player's own choice, nothing to tell him in the main menu
				stop("joined a friend through an invite");
			}
			g_auto.host = false;
			g_auto.connect = invite.c_str();
			g_auto.connect_tries = 0;
			g_auto.next_connect = 0;
			g_auto.welcomed = false;
		}
	}

	if (g_auto.host && !g_auto.host_done && !active() && level_ready)
	{
		g_auto.host_done = true;
		start_host(g_auto.host_port);
	}
	if (!g_auto.connect.empty() && active() && m_phase != Phase::Connecting)
		g_auto.welcomed = true;
	if (!g_auto.connect.empty() && !active() && now >= g_auto.next_connect && g_auto.connect_tries < 120)
	{
		// Host not up yet: retry soon. Joined once and failed later: back off, do not hammer the host
		// (every attempt costs it a world save).
		g_auto.next_connect = now + (g_auto.welcomed ? 60000 : 5000);
		++g_auto.connect_tries;
		xr_string address = g_auto.connect;
		u16 port = kDefaultPort;
		const size_t colon = address.rfind(':');
		if (colon != xr_string::npos)
		{
			port = (u16)atoi(address.c_str() + colon + 1);
			address.erase(colon);
		}
		start_client(address.c_str(), port);
	}
	if (g_auto.status_every_s && active() && now >= g_auto.next_status)
	{
		g_auto.next_status = now + u64(g_auto.status_every_s) * 1000;
		print_status();
		if (world_up()) // Level().Objects of a level that is not up has nothing to count
			sync::dump_state("summary");
	}
	if (g_auto.shots_every_s && level_ready && now >= g_auto.next_shot)
	{
		g_auto.next_shot = now + u64(g_auto.shots_every_s) * 1000;
		Device.Screenshot();
	}
}

namespace
{
SilencePause g_silence;
u32 g_silence_shown = ~0u;

void host_silence_off(SilenceEnd reason)
{
	if (!g_silence.waiting)
		return;
	const bool give_back = g_silence.end();
	g_silence_shown = ~0u;
	if (give_back)
		Device.Pause(FALSE, TRUE, TRUE, "coop_host_silent");
	if (reason == SilenceEnd::HostAnswered)
		::Msg("[coop] the host answers again: the game runs on");
}

void host_silence_step()
{
	if (mode().leads_level() && !mode().decides_world())
		return; // nobody plays here: it waits for the host's process until its link times out, then it exits
	const bool listening = mgr().is_live_client() && g_pGameLevel;
	const u32 silent = listening ? mgr().session().ms_since_host_heard() : 0;
	if (silent < kHostSilenceFreezeMs)
	{
		host_silence_off(listening ? SilenceEnd::HostAnswered : SilenceEnd::StoppedWaiting);
		return;
	}
	if (!g_silence.waiting)
	{
		if (g_silence.begin(Device.Paused()))
			Device.Pause(TRUE, TRUE, TRUE, "coop_host_silent");
		::Msg("[coop] the host does not answer (%u ms): the game waits for it, out after %u s", silent,
		    kHostSilenceLeaveMs / 1000);
	}
	if (silent >= kHostSilenceLeaveMs)
	{
		mgr().session().drop_silent_host();
		return;
	}
	const u32 left = (kHostSilenceLeaveMs - silent + 999) / 1000;
	if (left != g_silence_shown)
	{
		g_silence_shown = left;
		hud_text::say_n("st_coop_host_silent", "No connection to the host - waiting %u s", left);
	}
}
} // namespace

// The mode stamp (xrCoop/coop_mode_stamp.h, coop.mode_stamp in Lua) is bumped where an answer of the mode facade can change:
// - here, at the start of every frame, in every process, in a session or not;
// - set_phase: the session starts, stops or changes its phase, the roles of this process change, Off puts the none mode back;
// - enter_mode / enter_mode_of_welcome: a mode is installed; a failed start that put none back;
// - the session's on_peer_joined / on_peer_left: a peer joins or leaves (a map server's players of its level, carried by its world,
//   come the same way);
// - after each update of the session and of a map server's world link below, and after sync::frame: what the messages of that update
//   and the mode layer's frame changed;
// - coop_levels.cpp at each change of the levels' table, of its split and of this process's view of them (a character changes its
//   level, a seat goes, a world is replaced);
// - srv/coop_mapserver.cpp when a map-server link appears or goes;
// - coop_script.cpp register_raw: a Lua state is made (a level starts or is loaded).
void Manager::frame()
{
	g_mode_stamp.bump();
	PROF_EVENT("coop/coop_manager/frame");
	autostart(); // the Core's keys, then the layers' boots (each reads its own keys and makes its own starts)
	if (session_ahead())
		start_text_sizes(); // the manifest's text sizes, read ahead from the frame that knows a session comes (once per process)
	if (m_phase == Phase::Off)
		return;
	// The link stays held until this machine plays normally again, not just until its last load step: the first frames
	// after a load (precache, the first update of every script, a client's way to live) can each stall longer than the
	// silence timeout. Until then every frame re-arms the hold, so a hang still goes silent kLoadHoldMs after its last
	// frame; a crash releases it at once and for good (on_crash seals it: this arm is refused even if the crash came after
	// the read of g_crashed). Afterwards a stall must look like silence to the peers.
	link_hold::FrameState fs;
	fs.load_steps_queued = !g_loading_events.empty();
	fs.precache_frames = g_pGameLevel && Device.dwPrecacheFrame != 0;
	fs.joining_world = m_phase == Phase::LoadingWorld;
	fs.crashed = g_crashed.load();
	if (m_phase == Phase::Live && mode().actor_is_player()) // the level's online objects come after live
	{
		const u64 live_for = now_ms() - m_live_since_ms;
		fs.live_ms = live_for < u64(link_hold::kNotLive) ? u32(live_for) : link_hold::kNotLive - 1;
	}
	m_session.hold_connection(link_hold::keep_held(fs) ? kLoadHoldMs : 0);
	if (m_map_server)
	{
		m_world.update(now_ms()); // the world server first: what a player said comes down in its Tunnels
		g_mode_stamp.bump();
		if (m_phase == Phase::Off)
			return;
		m_session.set_world_epoch(m_world.world_epoch());
	}
	m_session.update(now_ms());
	g_mode_stamp.bump();
	host_silence_step(); // a silent host freezes the client
	join::frame();
	sync::frame();
	g_mode_stamp.bump(); // the mode layer's own frame ran inside sync::frame (seats, the levels' map, the transfers)
	health_ledger::frame(); // who lowered the own actor's health (a diagnostic line)
}

void Manager::print_status() const
{
	::Msg("[coop] build '%s', protocol %u", build_id(), kProtocolVersion);
	::Msg("[coop] phase %s, self #%u, nick '%s'", phase_name(m_phase), m_session.self(), nick());
	::Msg("[coop] mode %s", mode().name()); // the session's (xrCoop/coop_mode.h), none outside one
	lua_errors::print_status(); // also outside a session (the switch, what was survived before)
	if (!active())
		return;
	::Msg("[coop] silence timeout %u ms, keep-alive services %llu", kPeerTimeoutMs, m_session.keepalive_services());
	for (const PeerInfo& p : m_session.peers())
		::Msg("[coop]   #%u %-16s rtt %4u ms loss %4.1f%% %s %s", p.id, p.nick.c_str(), p.rtt_ms,
		    p.packet_loss * 100.f, p.state == PeerState::Joined ? "joined" : "connecting", p.address.c_str());
	const NetSim& sim = m_session.netsim();
	if (sim.enabled())
		::Msg("[coop] netsim: lag %u ms, jitter %u ms, loss %.1f%%", sim.lag_ms, sim.jitter_ms, sim.loss * 100.f);
	if (mode().decides_world())
	{
		// the host player's LocalLink; "refused" are the messages not moved onto it (the host's direct paths)
		const LocalLink::Stats& ls = m_link.stats();
		::Msg("[coop] local link (the host player): to the server %llu, to the host player %llu, refused %llu (not moved "
		      "onto the link), queued %u / %u, oversize %llu, overflow %llu, stale %llu (an older world)",
		    ls.to_server, ls.to_client, ls.refused, u32(m_link.queued_to_server()), u32(m_link.queued_to_client()),
		    ls.oversize, ls.overflow, ls.stale);
	}
	for (u16 type : m_session.stats_types())
	{
		const MsgStats& s = m_session.stats(type);
		::Msg("[coop]   %-18s out %6llu msg %9llu B | in %6llu msg %9llu B", msg_name(type), s.sent_count,
		    s.sent_bytes, s.recv_count, s.recv_bytes);
	}
	// game messages that met a world that was not there (xrCoop/coop_world_gate.h)
	const Session::WorldGateStats gs = m_session.world_gate_stats();
	const char* world_now = "up";
	switch (world_state())
	{
	case wgate::World::Up: break;
	case wgate::World::Hole: world_now = "HOLE (a level is being built or torn down)"; break;
	case wgate::World::Absent: world_now = "absent (this machine is not in the host's world)"; break;
	case wgate::World::Joining: world_now = "joining (waiting for the client's world)"; break;
	}
	::Msg("[coop] world now: %s; %llu gap(s) with a game message due; waiting %u (%u B): ran %llu, void %llu (older world), "
	      "expired %llu, pushed out %llu, sender gone %llu",
	    world_now, gs.gaps, u32(gs.queued), u32(gs.queued_bytes), gs.hold.replayed, gs.hold.void_epoch, gs.hold.expired,
	    gs.hold.evicted, gs.hold.gone);
	for (u16 type : m_session.stats_types())
	{
		const MsgStats& s = m_session.stats(type);
		const auto lost = m_session.world_gate_losses(static_cast<Msg>(type));
		if (s.world_held || s.world_dropped || lost.evicted || lost.voided)
			::Msg("[coop]   no world: %-18s %6llu waited, %6llu dropped, %6llu void, %6llu evicted", msg_name(type),
				s.world_held, s.world_dropped, lost.voided, lost.evicted);
	}
	join::print_status();
	sync::print_status();
}

// facade: GamePersistent pumps the manager at its frame hook.
void on_frame()
{
	Manager::get().frame();
}

// A quit with a session up ends the sessions here, with the engine and the log up, not in the Manager's static destructor inside
// the CRT's exit (its Bye, its transport and the keep-alive thread would end after the log closed, unseen). The same
// Session::shutdown in the order of the members' destruction (m_session before m_world); the destructor finds both idle. The
// world server stopped its session before its quit; a map server, a co-op host and a client end theirs here.
void Manager::app_end()
{
	g_text_sizes.stop(); // its readers end here, not in the module's unload
	if (active())
		::Msg("[coop] the game quits: the session ends here (phase %s)", phase_name(m_phase));
	m_session.shutdown("session destroyed"); // the reason the destructor gave: what the peers read does not change
	m_world.shutdown("session destroyed");
}

// facade: GamePersistent stops the manager at its shutdown hook.
void on_app_end()
{
	Manager::get().app_end();
}

void on_blocking_work()
{
	Manager& m = Manager::get();
	if (const u32 ms = link_hold::blocking_work_hold_ms(m.active(), g_crashed.load()))
		m.world_session().hold_connection(ms); // atomics only: fine from a loader thread; refused after a crash
}

// In a session no screen waits for a key after a load, whoever decides the world: the group's screens come off together
// (LoadWait Enter), and a player held at "press any key" stands in the world while the others play. The stock option
// keypress_on_start is the player's own: it is only read here, so his single player keeps it.
bool skip_keypress_on_load()
{
	if (mgr().active())
		return true;
	return ascii::find_key(Core.Params, "-coop_host") || ascii::find_key(Core.Params, "-coop_connect");
}
} // namespace coop
