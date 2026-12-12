#include "stdafx.h"
#include "pch_script.h"
#include "coop_debug.h"
#include "coop_progress.h"
#include "coop_debug_travel.h"
#include "coop_manager.h"
#include "xrCoop/coop_mode.h"
#include "coop_net.h"
#include "coop_script.h"
#include "coop_ai.h" // coop.debug.unseen: npc_ai::debug_unseen
#include "xrCoop/coop_lua_errors.h" // lua_errors::line_allowed: the log budget
#include "Level.h"
#include "xrServer_Objects.h" // log_update_misfit: the entity's id and section

#include "../../xrEngine/XR_IOConsole.h"
#include "../../xrEngine/xr_ioc_cmd.h"
#include "Actor_Flags.h"

#include <cmath>
#include <string>

// See coop_debug.h; the rules are xrCoop/coop_debug_rules.h.

namespace coop
{
namespace debug
{
namespace
{
constexpr size_t kMaxSay = 2048; // a line of coop.debug.say
constexpr u64 kLogBurst = 10; // a repeating line of this module: the first ones in full, then one in a hundred

struct Stats
{
	u64 states_sent = 0; // broadcasts of a change (the world server)
	u64 states_to_one = 0; // the state at the end of a join
	u64 states_in = 0; // news taken (a player's machine, a map server)
	u64 stale = 0; // a serial seen already
	u64 bad = 0; // malformed
	u64 god_hits = 0; // PlayerHit not sent: god
	u64 requests_refused = 0; // coop.dbg.* while off
	u64 cheats_refused = 0; // the engine's -dbg cheats in a session
};

ServerState g_server; // the world server's state
StateMsg g_seen; // the last DebugState this process took (a player's machine, the host player's half, a map server)
bool g_seen_any = false;
u8 g_applied = 0; // the flags this machine set on its own actor from DebugState (apply_local)
u8 g_parked = 0; // the player's own flags this machine took off its actor for the session (park_own), back at its end
bool g_keep_own_flags = false; // the next reset is of a world replaced inside the session (keep_own_flags_through_next_reset)
bool g_dirty = false; // the world server: a change to send
Stats g_stats;

// Every process logs debug output. The console layer also sends it to its window and back to an operator.
void say(const char* line)
{
	::Msg("%s", line);
	coop::console_line(line);
}

void say(const std::string& line) { say(line.c_str()); }

// This process is a client that holds the host's rights of a world server.
bool operator_here() { return mgr().active() && !mode().decides_world() && mgr().session().self_host_rights(); }

// The operator's console: the line goes to the world server as an OperatorCommand; the server checks it again and answers. The
// mode checks and sends it (a player of a server world), this keeps the lines.
void send_to_server(const std::string& line)
{
	switch (mode().send_operator_command(line))
	{
	case OperatorSend::Refused:
		say("! [coop] " + line.substr(0, line.find(' ')) + ": this line cannot go to the server (one blank between words, no ';')");
		return;
	case OperatorSend::Unreachable: say("! [coop] the world server is not reachable now"); return;
	case OperatorSend::Sent: break;
	}
	say("[coop] sent to the world server: " + line);
}

bool keeps_debug_flags() { return mgr().active() && mode().decides_world(); }

// The world server's own state, or the last one this process took.
const StateMsg& seen_or_empty()
{
	static const StateMsg none;
	return g_seen_any ? g_seen : none;
}

std::string flag_words(u8 flags)
{
	std::string s;
	if (flags & kFlagGod)
		s += " god";
	if (flags & kFlagAmmo)
		s += " ammo";
	if (flags & kFlagInvisible)
		s += " invisible";
	if (flags & kFlagNoNeeds)
		s += " no_needs";
	if (flags & kFlagNoPartWear)
		s += " no_part_wear";
	return s.empty() ? std::string(" none") : s;
}

std::string nick_of(PeerId peer)
{
	for (const PeerInfo& p : mgr().session().players())
		if (p.id == peer)
			return p.nick;
	return "?";
}

bool is_player_peer(PeerId peer)
{
	for (const PeerInfo& p : mgr().session().players())
		if (p.id == peer)
			return true;
	return false;
}

u8 actor_flags()
{
	return u8((psActorFlags.test(AF_GODMODE) ? kFlagGod : 0) | (psActorFlags.test(AF_UNLIMITEDAMMO) ? kFlagAmmo : 0));
}

void set_actor_flags(u8 bits, bool value)
{
	if (bits & kFlagGod)
		psActorFlags.set(AF_GODMODE, value ? TRUE : FALSE);
	if (bits & kFlagAmmo)
		psActorFlags.set(AF_UNLIMITEDAMMO, value ? TRUE : FALSE);
}

bool has_own_player() { return mgr().active() && mode().actor_is_player(); }

// In a session the server decides the personal flags (§B.8): the player's own (g_god of before the session) go off and are kept for
// the session's end. -> the flags taken now.
u8 park_own_flags(bool has_player)
{
	const Parking p = park_own(g_parked, g_applied, actor_flags(), has_player);
	g_parked = p.parked;
	if (p.take)
	{
		set_actor_flags(p.take, false);
		::Msg("[coop] debug: my own flags are off for the session (the server decides them, F7):%s; back at its end",
		    flag_words(p.take).c_str());
	}
	return p.take;
}

// This machine's own actor follows its row of the state (§B.9). A map server's and the dedicated host's actor is a ghost: it keeps what
// it has (the map server keeps AF_GODMODE on its ghost for good, coop_mapserver.cpp ghost_frame).
void apply_own_actor(const StateMsg& m)
{
	const bool has_player = has_own_player();
	park_own_flags(has_player); // a client's first DebugState is its first moment in the session
	const LocalApply a = apply_local(g_applied, wanted_local(m, mgr().self(), has_player), actor_flags());
	if (a.set)
		set_actor_flags(a.set, true);
	if (a.clear)
		set_actor_flags(a.clear, false);
	g_applied = a.applied;
	if (a.set || a.clear)
		::Msg("[coop] debug: my flags from the server:%s on,%s off", flag_words(a.set).c_str(), flag_words(a.clear).c_str());
}

// Takes back what this machine set (the session is over, or its world was replaced).
void take_back_own_flags()
{
	const LocalApply a = apply_local(g_applied, 0, actor_flags());
	if (a.clear)
	{
		set_actor_flags(a.clear, false);
		::Msg("[coop] debug: the server's flags taken back:%s", flag_words(a.clear).c_str());
	}
	g_applied = 0;
}

void fire_changed(bool on, Source source)
{
	if (!on)
	{
		progress::revoke_profiles();
		destinations::cancel();
	}
	script::queue_callback("coop_debug_changed", {script::cb_bool(on), script::cb_str(source_name(source))});
}

// The world server: its state changed. Sent from the next frame, to everybody; the Lua of this process hears it now.
void server_changed()
{
	g_dirty = true;
	fire_changed(g_server.on(), g_server.source());
}

void write_server_state(Writer& w) { write_state(w, g_server.message()); }

// Msg::DebugState: a player's machine (a remote client's session, the host player's LocalLink) and a map server's bridge.
void client_on_state(PeerId from, Reader& r)
{
	if (from != kHostPeer || !mgr().active())
		return;
	StateMsg m;
	if (!read_state(r, m))
	{
		++g_stats.bad;
		if (lua_errors::line_allowed(g_stats.bad, kLogBurst))
			::Msg("! [coop] debug: a malformed DebugState from the server (#%llu): ignored", g_stats.bad);
		return;
	}
	if (!is_news(g_seen_any, g_seen.serial, m.serial))
	{
		++g_stats.stale;
		return;
	}
	const bool was_on = g_seen_any && g_seen.on;
	const Source was_source = g_seen_any ? g_seen.source : Source::Off;
	g_seen = std::move(m);
	g_seen_any = true;
	++g_stats.states_in;
	apply_own_actor(g_seen);
	if (keeps_debug_flags())
		return; // the host's process: its world server's half told its Lua already
	if (g_seen.on != was_on || g_seen.source != was_source)
		::Msg("[coop] debug of the server: %s (%s)", g_seen.on ? "on" : "off", source_name(g_seen.source));
	fire_changed(g_seen.on, g_seen.source);
}

// ---------------------------------------------------------------- the console

void print_state()
{
	if (keeps_debug_flags())
	{
		say(make_string("[coop] debug: %s (%s), serial %u", g_server.on() ? "on" : "off", source_name(g_server.source()), g_server.serial())
		        .c_str());
		for (const auto& it : g_server.all_flags())
			say(make_string("[coop]   #%u '%s':%s", it.first, nick_of(it.first).c_str(), flag_words(it.second).c_str()).c_str());
		if (g_server.on() && g_server.all_flags().empty())
			say("[coop]   no player has personal flags");
		return;
	}
	if (!mgr().active())
	{
		say(make_string("[coop] debug: no co-op session (the key -dbg %s: a session hosted from here starts with the debug on)",
		    Core.isDebug() ? "is given" : "is not given")
		        .c_str());
		return;
	}
	const StateMsg& m = seen_or_empty();
	say(make_string("[coop] debug of the server: %s (%s), serial %u%s", m.on ? "on" : "off", source_name(m.source), m.serial,
	    g_seen_any ? "" : ", nothing heard yet")
	        .c_str());
	for (const FlagRow& row : m.rows)
		say(make_string("[coop]   #%u:%s", row.peer, flag_words(row.flags).c_str()).c_str());
}

void console_switch(LPCSTR args)
{
	const Switch sw = parse_switch(args ? args : "");
	if (sw == Switch::Bad)
	{
		say("! coop_debug [on | off]: the state without an argument");
		return;
	}
	if (sw == Switch::Status)
	{
		print_state();
		return;
	}
	switch (switch_allowed(mgr().active(), keeps_debug_flags(), operator_here()))
	{
	case Operator::Ok: break;
	case Operator::NoSession:
		say("! [coop] coop_debug: no co-op session (a host started with the key -dbg has the debug on from the start)");
		return;
	case Operator::ToServer: send_to_server(sw == Switch::On ? "coop_debug on" : "coop_debug off"); return;
	case Operator::NotServer:
	case Operator::DebugOff:
	case Operator::ServerConsoleOnly:
		say("! [coop] coop_debug: the server's debug is switched in the server's console (the host's, or the dedicated host's window)");
		return;
	}
	const bool on = sw == Switch::On;
	if (!(on ? g_server.switch_on(Source::Console) : g_server.switch_off()))
	{
		say(make_string("[coop] debug is %s already (%s)", on ? "on" : "off", source_name(g_server.source())).c_str());
		return;
	}
	server_changed();
	say(on ? "[coop] debug: on (console). Every player may use the debug window (F7); coop_dbg runs its commands here" :
	         "[coop] debug: off (console). The personal flags of every player are gone");
}

struct ConsoleCall
{
	const std::string* line;
	const ConsoleLine* parsed;
};

void set_string(lua_State* L, const char* key, const std::string& v)
{
	lua_pushlstring(L, v.data(), v.size());
	lua_setfield(L, -2, key);
}

// coop_debug_server.console(line, {cmd, player, peer, keys = {k = v}, words = {...}, rest})
int push_console_call(lua_State* L, const void* ctx)
{
	const ConsoleCall& c = *static_cast<const ConsoleCall*>(ctx);
	lua_pushlstring(L, c.line->data(), c.line->size());
	const ConsoleLine& p = *c.parsed;
	lua_createtable(L, 0, 6);
	set_string(L, "cmd", p.cmd);
	if (!p.player.empty())
		set_string(L, "player", p.player);
	if (p.player_number)
	{
		lua_pushnumber(L, lua_Number(p.peer));
		lua_setfield(L, -2, "peer");
	}
	lua_createtable(L, 0, int(p.keys.size()));
	for (const auto& kv : p.keys)
		set_string(L, kv.first.c_str(), kv.second);
	lua_setfield(L, -2, "keys");
	lua_createtable(L, int(p.words.size()), 0);
	for (size_t i = 0; i < p.words.size(); ++i)
	{
		lua_pushlstring(L, p.words[i].data(), p.words[i].size());
		lua_rawseti(L, -2, int(i + 1));
	}
	lua_setfield(L, -2, "words");
	set_string(L, "rest", p.rest);
	return 2;
}

void console_dbg(LPCSTR args)
{
	const std::string line = args ? args : "";
	ConsoleLine parsed;
	std::string why;
	if (!parse_console_line(line, parsed, why))
	{
		say("! coop_dbg: " + why);
		return;
	}
	switch (console_allowed(mgr().active(), keeps_debug_flags(), g_server.on(), parsed.cmd, operator_here()))
	{
	case Operator::Ok: break;
	case Operator::NoSession: say("! [coop] coop_dbg: no co-op session"); return;
	case Operator::NotServer: say("! [coop] coop_dbg: the server's console only (the host's, or the dedicated host's window)"); return;
	case Operator::DebugOff: say("! [coop] coop_dbg: debug_off (coop_debug on first)"); return;
	case Operator::ServerConsoleOnly: say("! [coop] coop_dbg " + parsed.cmd + ": the world server's own console only"); return;
	case Operator::ToServer: send_to_server("coop_dbg " + std::string(detail::trim(line))); return;
	}
	const ConsoleCall call{&line, &parsed};
	switch (script::call_now("coop_debug_server", "console", &push_console_call, &call))
	{
	case script::CallResult::Done: break; // its answer is said by the Lua (coop.debug.say)
	case script::CallResult::NotReady: say("! [coop] coop_dbg: the world's Lua is not up yet (no level)"); break;
	case script::CallResult::Failed: say("! [coop] coop_dbg: coop_debug_server.console failed, see the log"); break;
	}
}

class CCC_CoopDebug : public IConsole_Command
{
public:
	CCC_CoopDebug(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR args) override { console_switch(args); }
	void Info(TInfo& I) override
	{
		xr_strcpy(I, "the server's debug, as sv_cheats: coop_debug on | off (the server's console), without an argument the state");
	}
};

class CCC_CoopDbg : public IConsole_Command
{
public:
	CCC_CoopDbg(LPCSTR N) : IConsole_Command(N)
	{
		bEmptyArgsHandled = true;
		bLowerCaseArgs = false; // a nick, a value, the operator's Lua keep their case
	}
	void Execute(LPCSTR args) override { console_dbg(args); }
	void Info(TInfo& I) override
	{
		xr_strcpy(I, "a debug command in the server's console (coop_debug on first): coop_dbg <command> [@player] [key=value ...]; coop_dbg help");
	}
};

// ---------------------------------------------------------------- Lua

bool arg_peer(lua_State* L, int idx, PeerId& out)
{
	if (lua_type(L, idx) != LUA_TNUMBER)
		return false;
	const double v = double(lua_tonumber(L, idx));
	if (!std::isfinite(v) || v < 0.0 || v >= double(kMaxPeerSlots) || v != std::floor(v))
		return false;
	out = PeerId(v);
	return true;
}

int fail(lua_State* L, const char* why)
{
	lua_pushboolean(L, 0);
	lua_pushstring(L, why);
	return 2;
}

// coop.debug.state() -> {on, source, serial, operator, mine, actor, parked, flags = {[peer] = bits}}
int l_state(lua_State* L)
{
	const bool ws = keeps_debug_flags();
	const StateMsg m = ws ? g_server.message() : seen_or_empty();
	lua_createtable(L, 0, 8);
	// What this process's actor has now (AF_GODMODE, AF_UNLIMITEDAMMO). Lua cannot read it otherwise: the console's g_god exists
	// only in a process started with -dbg, and a player's machine has no -dbg.
	lua_pushnumber(L, lua_Number(actor_flags()));
	lua_setfield(L, -2, "actor");
	lua_pushnumber(L, lua_Number(g_parked));
	lua_setfield(L, -2, "parked");
	lua_pushboolean(L, m.on ? 1 : 0);
	lua_setfield(L, -2, "on");
	lua_pushstring(L, source_name(m.source));
	lua_setfield(L, -2, "source");
	lua_pushnumber(L, lua_Number(m.serial));
	lua_setfield(L, -2, "serial");
	lua_pushboolean(L, ws ? 1 : 0);
	lua_setfield(L, -2, "operator");
	lua_pushnumber(L, lua_Number(has_own_player() ? m.flags_of(mgr().self()) : 0));
	lua_setfield(L, -2, "mine");
	lua_createtable(L, 0, int(m.rows.size()));
	for (const FlagRow& row : m.rows)
	{
		lua_pushnumber(L, lua_Number(row.flags));
		lua_rawseti(L, -2, int(row.peer));
	}
	lua_setfield(L, -2, "flags");
	return 1;
}

// coop.debug.flags(peer) -> bits
int l_flags(lua_State* L)
{
	PeerId peer = kInvalidPeer;
	lua_pushnumber(L, arg_peer(L, 1, peer) ? lua_Number(flags(peer)) : lua_Number(0));
	return 1;
}

// A boolean field of the flags table; absent keeps the bit.
bool table_bit(lua_State* L, const char* key, u8 bit, u8& bits, bool& bad)
{
	lua_getfield(L, 2, key);
	const int t = lua_type(L, -1);
	if (t == LUA_TBOOLEAN)
	{
		if (lua_toboolean(L, -1))
			bits = u8(bits | bit);
		else
			bits = u8(bits & ~bit);
	}
	else if (t != LUA_TNIL)
		bad = true;
	lua_pop(L, 1);
	return !bad;
}

// coop.debug.set_flags(peer, bits | {god, ammo, invis, no_needs, no_part_wear}) -> true | false, why
int l_set_flags(lua_State* L)
{
	if (!keeps_debug_flags())
		return fail(L, "the world server only");
	PeerId peer = kInvalidPeer;
	if (!arg_peer(L, 1, peer))
		return fail(L, "bad peer");
	if (!is_player_peer(peer))
		return fail(L, "no such player");
	u8 bits = g_server.flags(peer);
	if (lua_type(L, 2) == LUA_TNUMBER)
	{
		const double v = double(lua_tonumber(L, 2));
		if (!std::isfinite(v) || v < 0.0 || v > double(kFlagsAll) || v != std::floor(v))
			return fail(L, "bad flags");
		bits = u8(v);
	}
	else if (lua_type(L, 2) == LUA_TTABLE)
	{
		bool bad = false;
		table_bit(L, "god", kFlagGod, bits, bad);
		table_bit(L, "ammo", kFlagAmmo, bits, bad);
		table_bit(L, "invis", kFlagInvisible, bits, bad);
		table_bit(L, "no_needs", kFlagNoNeeds, bits, bad);
		table_bit(L, "no_part_wear", kFlagNoPartWear, bits, bad);
		if (bad)
			return fail(L, "bad flags");
	}
	else
		return fail(L, "bad flags");
	switch (g_server.set_flags(peer, bits))
	{
	case ServerState::FlagsResult::Changed:
		server_changed();
		::Msg("[coop] debug: #%u '%s' flags:%s", peer, nick_of(peer).c_str(), flag_words(bits).c_str());
		break;
	case ServerState::FlagsResult::Same: break;
	case ServerState::FlagsResult::DebugOff: return fail(L, kRefusedOff);
	case ServerState::FlagsResult::BadFlags: return fail(L, "bad flags");
	case ServerState::FlagsResult::BadPeer: return fail(L, "bad peer");
	}
	lua_pushboolean(L, 1);
	return 1;
}

int l_is_operator(lua_State* L)
{
	lua_pushboolean(L, keeps_debug_flags() ? 1 : 0);
	return 1;
}

// coop.debug.park_own() -> bits taken: the player's own flags off now, as at the session's start, and back at its end (the F7 "Me"
// page switches off a flag his actor has and the server's row does not). Nothing out of a session or without a player.
int l_park_own(lua_State* L)
{
	lua_pushnumber(L, lua_Number(park_own_flags(has_own_player())));
	return 1;
}

// coop.debug.say(line)
int l_say(lua_State* L)
{
	size_t n = 0;
	const char* s = lua_type(L, 1) == LUA_TSTRING ? lua_tolstring(L, 1, &n) : nullptr;
	if (s)
		say(std::string(s, n < kMaxSay ? n : kMaxSay));
	return 0;
}

// coop.debug.unseen(id) -> bool (coop_npc_combat asks it in xr_combat_ignore.is_enemy for every enemy candidate)
int l_unseen(lua_State* L)
{
	bool yes = false;
	if (lua_type(L, 1) == LUA_TNUMBER && g_pGameLevel && anyone_has(kFlagInvisible))
	{
		const double v = double(lua_tonumber(L, 1));
		if (std::isfinite(v) && v >= 0.0 && v < 65535.0 && v == std::floor(v))
			yes = npc_ai::debug_unseen(Level().Objects.net_Find(u16(v)));
	}
	lua_pushboolean(L, yes ? 1 : 0);
	return 1;
}

// Where the items of the configs live: the CInifile objects alive now by file, the largest
// first, and the DLTX cache of parsed files. A report for the log; it changes nothing.
class CCC_CoopIniStats : public IConsole_Command
{
public:
	CCC_CoopIniStats(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override
	{
		xr_vector<CInifile::LiveRow> rows;
		u64 instances = 0, sections = 0, items = 0, distinct = 0;
		CInifile::LiveStats(rows, instances, sections, items, distinct);
		u64 cache_files = 0, cache_bytes = 0, cache_sections = 0;
		CInifile::GetCacheStats(cache_files, cache_bytes, cache_sections);
		::Msg("[coop] coop_ini_stats: %llu ini objects alive in %u files: %llu sections, %llu items, of them %llu in memory once "
		      "(%llu MB, %u bytes an item; the rest is shared with another object); the cache of parsed files: %llu files, "
		      "%llu sections, %llu MB by its own count",
		    instances, u32(rows.size()), sections, items, distinct, distinct * sizeof(CInifile::Item) / (1024 * 1024),
		    u32(sizeof(CInifile::Item)), cache_files, cache_sections, cache_bytes / (1024 * 1024));
		const size_t shown = rows.size() < 30 ? rows.size() : 30;
		for (size_t i = 0; i < shown; ++i)
			::Msg("[coop]   %9llu items %7llu sections x%-4u %s", rows[i].items, rows[i].sections, rows[i].instances, rows[i].file.c_str());
	}
	void Info(TInfo& I) override { xr_strcpy(I, "this process: the ini objects alive by file, the largest first, and the cache of parsed files"); }
};

class CCC_CoopMemoryMap : public IConsole_Command
{
public:
	CCC_CoopMemoryMap(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; }
	void Execute(LPCSTR) override { log_address_space(); }
	void Info(TInfo& I) override { xr_strcpy(I, "this process: committed memory by kind and the largest private allocations"); }
};
} // namespace

// ---------------------------------------------------------------- the operator of a world server

// Declared in coop_dedicated.cpp (run_for), the one caller. `rest`: what follows "coop_dbg " in a line that passed op::command_verdict.
// The line runs as a request of the operator's peer, never as the server's console: coop_debug_server.operator_console(line, parsed,
// peer) decides with his identity (a script without that function refuses: nothing runs). The server console's own commands (Lua) are
// refused here, before any Lua.
void operator_dbg(PeerId from, const std::string& rest)
{
	ConsoleLine parsed;
	std::string why;
	if (!parse_console_line(rest, parsed, why))
	{
		say("! coop_dbg: " + why);
		return;
	}
	switch (remote_console_allowed(mgr().active(), g_server.on(), parsed.cmd))
	{
	case Operator::Ok: break;
	case Operator::NoSession: say("! [coop] coop_dbg: no co-op session"); return;
	case Operator::DebugOff: say("! [coop] coop_dbg: debug_off (coop_debug on first)"); return;
	case Operator::ServerConsoleOnly:
	case Operator::NotServer:
	case Operator::ToServer:
		::Msg("! [coop] operator #%u: coop_dbg %s refused (the server's console only)", from, parsed.cmd.c_str());
		say("! [coop] coop_dbg " + parsed.cmd + ": the world server's own console only");
		return;
	}
	struct Call
	{
		const std::string* line;
		const ConsoleLine* parsed;
		PeerId peer;
	};
	const Call call{&rest, &parsed, from};
	const auto push = [](lua_State* L, const void* ctx) -> int
	{
		const Call& c = *static_cast<const Call*>(ctx);
		const ConsoleCall inner{c.line, c.parsed};
		push_console_call(L, &inner);
		lua_pushnumber(L, lua_Number(c.peer));
		return 3;
	};
	switch (script::call_now("coop_debug_server", "operator_console", push, &call))
	{
	case script::CallResult::Done: break;
	case script::CallResult::NotReady: say("! [coop] coop_dbg: the world's Lua is not up yet (no level)"); break;
	case script::CallResult::Failed:
		say("! [coop] coop_dbg: refused, coop_debug_server.operator_console failed or is missing, see the log");
		break;
	}
}

// ---------------------------------------------------------------- the module

void install_server(Session&) {} // the world server takes no DebugState (it is HostOnly: a client that sends one is kicked)

void install_client(Endpoint& e) { e.on(Msg::DebugState, &client_on_state); }

void on_session_started()
{
	reset();
	park_own_flags(has_own_player()); // the host player's own flags; the dedicated host's ghost keeps what it has
	if (!keeps_debug_flags())
		return;
	if (Core.isDebug() && g_server.switch_on(Source::LaunchKey))
	{
		server_changed();
		::Msg("[coop] debug: on (the key -dbg of this host). coop_debug off switches it off");
	}
}

void keep_own_flags_through_next_reset() { g_keep_own_flags = true; }

void reset()
{
	if (flags_taken_at_reset(g_applied, g_keep_own_flags))
		take_back_own_flags();
	const Unparking u = unpark(g_parked, actor_flags(), g_keep_own_flags);
	if (u.give)
	{
		set_actor_flags(u.give, true);
		::Msg("[coop] debug: my own flags are back after the session:%s", flag_words(u.give).c_str());
	}
	g_parked = u.parked;
	if (!g_keep_own_flags)
	{
		destinations::cancel();
	}
	g_keep_own_flags = false;
	g_server.reset();
	g_seen = StateMsg();
	g_seen_any = false;
	g_dirty = false;
}

void on_peer_left(PeerId peer)
{
	if (keeps_debug_flags() && g_server.drop_peer(peer))
		server_changed();
}

void host_on_peer_in_world(PeerId peer)
{
	if (!keeps_debug_flags())
		return;
	Writer w(32);
	write_server_state(w);
	net::host_send(peer, Msg::DebugState, w);
	++g_stats.states_to_one;
}

void frame()
{
	if (!g_dirty)
		return;
	g_dirty = false;
	if (!keeps_debug_flags())
		return;
	Writer w(64);
	write_server_state(w);
	net::host_broadcast(Msg::DebugState, w);
	++g_stats.states_sent;
}

void print_status()
{
	const bool ws = keeps_debug_flags();
	const StateMsg m = ws ? g_server.message() : seen_or_empty();
	::Msg("[coop] debug: %s (%s), serial %u, %u player(s) with flags%s | states: sent %llu, at joins %llu, taken %llu, stale %llu, bad "
	      "%llu | god hits dropped %llu, coop.dbg requests refused %llu, local cheats refused %llu",
	    m.on ? "on" : "off", source_name(m.source), m.serial, u32(m.rows.size()), ws ? " (this is the server)" : "", g_stats.states_sent,
	    g_stats.states_to_one, g_stats.states_in, g_stats.stale, g_stats.bad, g_stats.god_hits, g_stats.requests_refused,
	    g_stats.cheats_refused);
}

bool on() { return keeps_debug_flags() ? g_server.on() : g_seen_any && g_seen.on; }

uint8_t flags(PeerId peer) { return keeps_debug_flags() ? g_server.flags(peer) : seen_or_empty().flags_of(peer); }

bool anyone_has(uint8_t flag)
{
	if (keeps_debug_flags())
	{
		for (const auto& it : g_server.all_flags())
			if (it.second & flag)
				return true;
		return false;
	}
	if (!g_seen_any || !g_seen.on)
		return false;
	for (const FlagRow& row : g_seen.rows)
		if (row.flags & flag)
			return true;
	return false;
}

bool host_drops_hit(PeerId peer)
{
	if (!(flags(peer) & kFlagGod))
		return false;
	++g_stats.god_hits;
	return true;
}

bool refuses_request(const std::string& name)
{
	if (!debug::refuses_request(name, g_server.on()))
		return false;
	++g_stats.requests_refused;
	if (lua_errors::line_allowed(g_stats.requests_refused, kLogBurst))
		::Msg("[coop] debug: request '%s' refused, the debug is off (#%llu)", name.c_str(), g_stats.requests_refused);
	return true;
}

bool refuse_local_cheat(const char* command)
{
	const char* name = command ? command : "";
	// No game yet: the line comes from the config of the start (user.ltx); no session can be up, so none is asked.
	const bool at_start = !g_pGamePersistent;
	switch (local_cheat(name, !at_start && mgr().active(), !at_start && keeps_debug_flags(), at_start))
	{
	case Cheat::Run: return false;
	case Cheat::StartConfig:
		::Msg("[coop] %s: not run from the config of the start (a cheat is a switch of one run, kept in no file)", name);
		return true;
	case Cheat::RefuseClient:
		++g_stats.cheats_refused;
		::Msg("! [coop] %s: in a co-op session the server turns the debug on (the host's F7, or coop_debug on in its console); "
		      "ask it for this in the debug window (F7)",
		    name);
		return true;
	case Cheat::ServerFlags:
		++g_stats.cheats_refused;
		::Msg("! [coop] %s: in a co-op session the personal flags go through the server's debug: F7, or coop_dbg %s @player on=1",
		    name, xr_strcmp(name, "g_god") ? "ammo" : "god");
		return true;
	}
	return false;
}

void log_update_misfit(CSE_Abstract* e, u32 read, u32 size)
{
	const CObject* go = e && g_pGameLevel ? Level().Objects.net_Find(e->ID) : nullptr;
	::Msg("! [coop] update of %u does not fit: the level's object [%s]%s wrote %u bytes, the server's entity [%s] read %u; the "
	      "stock FATAL follows",
	    e ? u32(e->ID) : 0u, go ? go->cNameSect().c_str() : "none", go && go->getDestroy() ? " (being destroyed)" : "", size,
	    e ? e->s_name.c_str() : "none", read);
}

// What the process's memory is made of, as the system sees it (a server's private memory is far more than the engine's own
// heap, and the heap alone does not say what the rest is). Committed memory by kind: private (heaps, stacks,
// VirtualAlloc), mapped files, images of the exe and its DLLs; then the largest private allocations, each as the whole range one
// VirtualAlloc made. A report for the log; it changes nothing.
void log_address_space()
{
	struct Block
	{
		u64 base = 0;
		u64 committed = 0;
		u64 reserved = 0;
	};
	xr_vector<Block> blocks;
	u64 private_mb = 0, mapped_mb = 0, image_mb = 0, reserved_mb = 0;
	MEMORY_BASIC_INFORMATION info;
	for (const u8* p = nullptr; VirtualQuery(p, &info, sizeof(info)) == sizeof(info);)
	{
		const u64 size = u64(info.RegionSize);
		if (info.State == MEM_COMMIT)
		{
			if (info.Type == MEM_PRIVATE)
				private_mb += size;
			else if (info.Type == MEM_MAPPED)
				mapped_mb += size;
			else
				image_mb += size;
		}
		else if (info.State == MEM_RESERVE)
			reserved_mb += size;
		if (info.State != MEM_FREE && info.Type == MEM_PRIVATE)
		{
			const u64 base = u64(reinterpret_cast<uintptr_t>(info.AllocationBase));
			if (blocks.empty() || blocks.back().base != base)
			{
				Block b;
				b.base = base;
				blocks.push_back(b);
			}
			(info.State == MEM_COMMIT ? blocks.back().committed : blocks.back().reserved) += size;
		}
		const u8* next = static_cast<const u8*>(info.BaseAddress) + info.RegionSize;
		if (next <= p)
			break; // the end of the address space
		p = next;
	}
	const u64 mb = 1024 * 1024;
	::Msg("[coop] coop_memory_map: committed: private %llu MB, mapped files %llu MB, images %llu MB; reserved and not committed "
	      "%llu MB; %u private allocations",
	    private_mb / mb, mapped_mb / mb, image_mb / mb, reserved_mb / mb, u32(blocks.size()));
	// by size: how many allocations of each size class, and how much they hold
	static const u64 kClass[] = {1 * mb, 4 * mb, 16 * mb, 64 * mb, 256 * mb, ~u64(0)};
	static const char* const kName[] = {"under 1 MB", "1-4 MB", "4-16 MB", "16-64 MB", "64-256 MB", "256 MB and more"};
	u32 count[6] = {};
	u64 total[6] = {};
	for (const Block& b : blocks)
		for (int i = 0; i < 6; ++i)
			if (b.committed < kClass[i])
			{
				++count[i];
				total[i] += b.committed;
				break;
			}
	for (int i = 0; i < 6; ++i)
		if (count[i])
			::Msg("[coop]   private allocations %-15s %6u, %5llu MB", kName[i], count[i], total[i] / mb);
	std::sort(blocks.begin(), blocks.end(), [](const Block& a, const Block& b) { return a.committed > b.committed; });
	const size_t shown = blocks.size() < 12 ? blocks.size() : 12;
	for (size_t i = 0; i < shown; ++i)
		::Msg("[coop]   %5llu MB committed, %5llu MB more reserved, at %016llx", blocks[i].committed / mb, blocks[i].reserved / mb,
		    blocks[i].base);
}

void register_console()
{
	CMD1(CCC_CoopDebug, "coop_debug");
	CMD1(CCC_CoopDbg, "coop_dbg");
	CMD1(CCC_CoopIniStats, "coop_ini_stats");
	CMD1(CCC_CoopMemoryMap, "coop_memory_map");
}

void register_lua(lua_State* L)
{
	static const luaL_Reg fns[] = {
		{"state", &l_state},
		{"flags", &l_flags},
		{"set_flags", &l_set_flags},
		{"is_operator", &l_is_operator},
		{"park_own", &l_park_own},
		{"say", &l_say},
		{"unseen", &l_unseen},
		{nullptr, nullptr},
	};
	lua_pushstring(L, "coop");
	lua_rawget(L, LUA_GLOBALSINDEX);
	if (!lua_istable(L, -1))
	{
		lua_pop(L, 1);
		return; // coop_script logs it
	}
	lua_createtable(L, 0, 8);
	for (const luaL_Reg* f = fns; f->name; ++f)
	{
		lua_pushcfunction(L, f->func);
		lua_setfield(L, -2, f->name);
	}
	lua_setfield(L, -2, "debug"); // coop.debug
	lua_pop(L, 1); // coop
	destinations::register_lua(L);
}
} // namespace debug
} // namespace coop
