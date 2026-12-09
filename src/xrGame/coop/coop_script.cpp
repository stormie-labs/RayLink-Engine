#include "stdafx.h"
#include "pch_script.h"
#include "coop_script.h"


#include "coop_manager.h"
#include "coop_net.h"
#include "coop_join.h"
#include "coop_world.h"
#include "coop_sync.h"
#include "coop_story.h"
#include "coop_survival.h"
#include "coop_players.h" // players::avatar_safemode (coop_equip.cpp)
#include "coop_instrument.h"
#include "coop_dialog.h" // dialog::host_talk_holder
#include "coop_requests.h" // requests::lua_explode_as, lua_lease_ids, lua_lease_waiting
#include "coop_writer.h" // writing::lua_writes
#include "coop_party.h"
#include "coop_trade.h" // trade::lua_search_window, lua_trade_deal
#include "coop_money.h" // the tables of the other modules: their register_lua
#include "coop_router.h"
#include "coop_sync_api.h"
#include "coop_game_settings.h"
#include "coop_levels.h"
#include "coop_debug.h"
#include "coop_objects.h"
#include "coop_vehicles.h"
#include "coop_progress.h"
#include "coop_initial_state.h"
#include "coop_player_touch.h"
#include "coop_checkpoints.h"
#include "coop_rest.h"
#include "coop_autosave.h"
#include "coop_lua.h" // lua_api: the registrar, the argument readers
#include "xrCoop/coop_lua_fn.h" // luafn: the protected call of <module>.<fn>, the message handler
#include "xrCoop/coop_lua_errors.h" // lua_errors::line_allowed: the log budget
#include "xrCoop/coop_mode.h" // register_layers_lua (the server's srv.*)
#include "xrCoop/coop_mode_stamp.h" // coop.mode_stamp
#include "xrCoop/srv/coop_mapserver_rules.h" // mapserver::is_bridge: Lua events of the map servers
#include "xrCoop/coop_limits.h" // limits::Pacer
#include "xrCoop/coop_roster.h" // who is listed as a player, who has the host's badge
#include "xrCoop/srv/coop_operator.h" // op::kMaxLine, op::allowed: coop.operator_command
#include "xrCoop/coop_task_audience.h" // task_audience::kMaxMembers: coop.story_task_audience
#include "xrCoop/coop_item_rider_rules.h" // riders::ReleaseBook behind coop.event_tick / coop.released_after
#include "srv/coop_dedicated.h"
#include "srv/coop_mapserver.h"

#include "ai_space.h"
#include "script_engine.h"
#include "Level.h"
#include "Actor.h"
#include "MainMenu.h"
#include "UIGameCustom.h"

#include <array>
#include <atomic>
#include <cmath>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <cstring>
#include <algorithm>
#include <chrono>
#include <vector>

using namespace luabind;

namespace coop
{
namespace script
{
namespace
{
constexpr size_t kMaxName = WorldEventReservations::kMaxName;
constexpr size_t kMaxPayload = 16 * 1024;
constexpr size_t kMaxOutbox = 512; // events queued by Lua, sent in frame()
constexpr size_t kMaxInbox = 4096; // events waiting for Lua until this machine is in the world: a level's load fills them
constexpr size_t kMaxInboxBytes = 4 * 1024 * 1024; // and their payloads (16 KB each at the most)
constexpr size_t kMaxChat = 64;
constexpr u32 kDeliverPerFrame = 64;
constexpr u64 kStaleMs = 120000; // an event older than this is not delivered any more
constexpr s32 kTargetAll = -1;
constexpr size_t kMaxStashKeys = 32;
constexpr size_t kMaxStashValue = 256 * 1024;
constexpr size_t kMaxListed = 300; // diff entries per category handed to Lua (the log has all of them)
constexpr u64 kRejectWaitMs = 300000; // a refusal that found no usable UI for 5 minutes is dropped

struct Outgoing
{
	s32 target = kTargetAll;
	std::string name, payload;
};

struct Incoming
{
	PeerId from = kInvalidPeer;
	std::string name, payload;
	u64 t_ms = 0;
	u64 tick = 0; // its place among the arrivals and the releases of entities here (g_tick)
};

struct ChatLine
{
	std::string nick, text;
	u64 t_ms = 0;
	PeerId from = kInvalidPeer; // the sender's peer, kInvalidPeer if not known
};

// An engine callback for Lua: SendScriptCallback(name, args...), queued by engine code (queue_callback), delivered from frame().
struct EngineEvent
{
	std::string name;
	std::vector<CallbackArg> args; // at most kMaxCallbackArgs
	u64 t_ms = 0;
};
constexpr size_t kMaxEngineEvents = 1024; // a dropped one is told to Lua in coop_events_lost (deliver_lost)
// send_script_callback reserves 16 Lua stack slots: traceback, SendScriptCallback, the name, then the arguments.
static_assert(kMaxCallbackArgs + 3 <= 16, "queue_callback arguments must fit the stack send_script_callback checks");

struct Stats
{
	u64 sent = 0; // events handed to the network (host: per message, not per receiver)
	u64 received = 0; // valid events received from the network
	u64 relayed = 0; // host: client events forwarded to other clients
	u64 delivered = 0; // coop_main.on_event calls that returned normally
	u64 send_rejected = 0; // coop.send_event refused (bad args, not ready, to myself, queue full)
	u64 send_recent_departure = 0;
	u64 send_held = 0; // frames a client held events back for the host's rate limit
	u64 drop_invalid = 0; // malformed / bad name / payload too big / bad target
	u64 drop_recent_departure = 0;
	u64 drop_not_ready = 0; // host: sender is still loading the world
	u64 drop_world_only = 0; // reserved events refused before a relay rewrites their sender
	u64 drop_overflow = 0; // inbox or chat queue full
	u64 drop_stale = 0; // waited too long for Lua
	u64 lua_errors = 0; // Lua error inside coop_main.on_event / on_chat / print_status
	u64 lua_missing = 0; // coop_main or the function is missing
	u64 chat_delivered = 0;
	u64 engine_events = 0, engine_delivered = 0, engine_dropped = 0; // engine callbacks
	u64 engine_invalid = 0; // queue_callback refused (bad name, too many or too long arguments)
	std::array<std::optional<u64>, kMaxPeerSlots> peer_left_at{};
};

// Host refusal waiting for a dialog. Kept outside Stats: reset() must not drop it.
struct Rejection
{
	bool pending = false;
	RejectReason reason = RejectReason::None;
	std::string text;
	std::vector<std::string> missing, extra, differ; // first kMaxListed of each
	u32 missing_total = 0, extra_total = 0, differ_total = 0;
	u64 t_ms = 0;
};

struct UiStats
{
	u64 rejections = 0; // refusals received
	u64 shown = 0; // coop_ui.on_rejected calls that returned normally
	u64 failed = 0; // coop_ui missing or Lua error
	u64 expired = 0; // no usable UI in time
	u64 stash_cleared = 0; // session ended with stashed values
};

// Co-op menu: what the window shows besides the live session, and "host when the next world is loaded".
// Survives reset(); main thread only (console, menu callbacks, frame pump).
struct MenuMemo
{
	u16 port = 0; // host: listen port, client: target port (0 = unknown, e.g. the -coop_host autostart)
	std::string address; // client: target address
	std::string last_error; // why the last session ended or could not start ("" = nothing to show)
	std::string last_code; // RejectReason name for refusals, else "start" / "left" / "failed" / Session::end_code
	bool last_by_user = false;
	u64 last_ms = 0;
	u64 rejected_ms = 0; // a refusal is more precise than the disconnect that follows it
	bool user_stop = false; // the next on_session_end was asked for by the player
	bool pending = false; // host as soon as a world newer than pending_gen is up
	u16 pending_port = 0;
	u32 pending_gen = 0;
	u64 pending_ms = 0;
	u64 ready_since = 0;
};
constexpr u64 kPendingMaxMs = 15 * 60 * 1000; // a forgotten "host after loading" must not open a port hours later
constexpr u64 kPendingSettleMs = 2000; // a new game changes level right after its first frame
constexpr u64 kRejectShadowMs = 3000;

MenuMemo g_menu;

// A client sent out of a world by the end of his session: the co-op window is not there to say why, so the main menu does as
// soon as it stands (coop_ui.on_session_end). Survives reset().
struct EndNotice
{
	bool pending = false;
	std::string code;
	std::string text;
};
EndNotice g_end;

Stats g_stats;
WorldEventReservations g_world_events;
std::deque<Outgoing> g_outbox;
std::deque<Incoming> g_inbox;
size_t g_inbox_bytes = 0;
u64 g_lua_back_ms = 0; // the last frame Lua was not ready (a load)
u32 g_lost_events = 0; // dropped since Lua was last told (coop_events_lost)
// One counter (xrCoop/coop_item_rider_rules.h) orders the events reaching the inbox and the releases of entities
// on this process, so Lua can tell a rider that waited while its weapon was released and replaced under the same name.
// Never reset: a tick only orders. Releases come on any game thread (coop_entities.cpp host_on_entity_released).
std::atomic<u64> g_tick{0};
std::atomic<u64> g_delivering{0}; // the tick of the event coop_main.on_event has now, 0 between events
std::mutex g_release_lock;
riders::ReleaseBook g_releases; // under g_release_lock
u64 g_release_serial = 0; // the releases noted in g_releases, never reset (under g_release_lock): coop.release_serial
std::deque<ChatLine> g_chat;
constexpr size_t kPluginChatHistoryCapacity = 128;
std::deque<ChatLine> g_plugin_chat_history;
struct PluginCommand
{
	u32 token;
	bool operator_only;
};
std::map<std::string, PluginCommand> g_plugin_commands;
u32 g_plugin_command_serial = 0;

struct PluginReward
{
	std::string player_digest;
	u32 amount;
	u32 added;
};
std::map<std::string, PluginReward> g_plugin_rewards;
bool g_plugin_timer_tick = false;

bool plugin_server_active() { return dedicated::on() && net::host() && mgr().session().is_active(); }
std::deque<EngineEvent> g_engine;
Rejection g_reject;
UiStats g_ui;
std::map<std::string, std::string> g_stash; // survives reset(): cleared by the pump when the session ends
size_t g_stash_bytes = 0;

// The log budget of each counted kind of line (lua_errors::line_allowed): first lines in full, then every 100th, so a broken
// addon cannot flood the log.
constexpr u64 kLogBurst = 10;

bool decides_world() { return mgr().active() && mode().decides_world(); }

bool lua_ready()
{
	if (!g_pGameLevel || !g_actor)
		return false;
	return net::live();
}

void write_event(Writer& w, PeerId origin, s32 target, const std::string& name, const std::string& payload)
{
	w.u32(origin);
	w.i32(target);
	w.str(name);
	w.str(payload);
}

// --- calling Lua -------------------------------------------------------------------------------

// Protected call of <module>.<fn>(args pushed by push_args), the module loaded on first use. Never throws, never leaves the stack
// dirty. A missing module or function and a Lua error are counted and logged.
template <typename PushArgs>
bool call_module(const char* module, const char* fn, PushArgs push_args)
{
	std::string error;
	const luafn::Fail f = luafn::call_named(ai().script_engine().lua(), module, fn, &luafn::traceback, push_args, 0,
	    [](lua_State*) {}, error);
	if (f == luafn::Fail::Missing)
	{
		++g_stats.lua_missing;
		if (lua_errors::line_allowed(g_stats.lua_missing, kLogBurst))
			::Msg("! [coop] lua: %s.%s is missing (gamedata/scripts/%s.script not installed?)", module, fn, module);
	}
	else if (f == luafn::Fail::LuaError)
	{
		++g_stats.lua_errors;
		if (lua_errors::line_allowed(g_stats.lua_errors, kLogBurst))
			::Msg("! [coop] lua error in %s.%s (#%llu, session continues): %s", module, fn, g_stats.lua_errors, error.c_str());
	}
	return f == luafn::Fail::None;
}

template <typename PushArgs>
bool call_lua(const char* fn, PushArgs push_args)
{
	return call_module("coop_main", fn, push_args);
}

// Protected SendScriptCallback(name, args...) (Anomaly _g.script). A name nobody AddScriptCallback-ed is not
// fatal there: axr_main.make_callback prints an error with a call stack and returns.
template <typename PushArgs>
bool send_script_callback(const char* name, PushArgs push_args)
{
	const luafn::Fail f = luafn::call_named(ai().script_engine().lua(), nullptr, "SendScriptCallback",
	    &luafn::traceback, luafn::DirectLookup{16},
	    [&](lua_State* L)
	    {
		    lua_pushstring(L, name);
		    return 1 + push_args(L);
	    },
	    0, [](lua_State*) {},
	    [&](lua_State* L)
	    {
		    ++g_stats.lua_errors;
		    if (lua_errors::line_allowed(g_stats.lua_errors, kLogBurst))
		    {
			    const char* err = lua_tostring(L, -1);
			    ::Msg("! [coop] lua error in callback %s (#%llu, session continues): %s", name, g_stats.lua_errors,
			        err ? err : "?");
		    }
	    });
	if (f == luafn::Fail::Missing)
	{
		++g_stats.lua_missing;
		if (lua_errors::line_allowed(g_stats.lua_missing, kLogBurst))
			::Msg("! [coop] lua: SendScriptCallback is missing, '%s' not fired", name);
	}
	return f == luafn::Fail::None;
}

// --- network -----------------------------------------------------------------------------------

void deliver_later(PeerId from, std::string&& name, std::string&& payload)
{
	g_inbox_bytes += name.size() + payload.size();
	while (!g_inbox.empty() && (g_inbox.size() >= kMaxInbox || g_inbox_bytes > kMaxInboxBytes))
	{
		g_inbox_bytes -= g_inbox.front().name.size() + g_inbox.front().payload.size();
		g_inbox.pop_front();
		++g_stats.drop_overflow;
		++g_lost_events;
		if (lua_errors::line_allowed(g_stats.drop_overflow, kLogBurst))
			::Msg("! [coop] script event queue full, oldest event dropped");
	}
	Incoming e;
	e.from = from;
	e.name = std::move(name);
	e.payload = std::move(payload);
	e.t_ms = mgr().now_ms();
	e.tick = ++g_tick;
	g_inbox.push_back(std::move(e));
}

void host_relay(PeerId origin, s32 target, const std::string& name, const std::string& payload, PeerId except)
{
	Writer w(name.size() + payload.size() + 16);
	write_event(w, origin, target, name, payload);
	if (target == kTargetAll)
		net::host_broadcast(Msg::ScriptEvent, w, Lane::Reliable, except);
	else
		net::host_send(PeerId(target), Msg::ScriptEvent, w);
	++g_stats.relayed;
}

bool read_event(PeerId from, Reader& r, PeerId& wire_origin, s32& target, std::string& name, std::string& payload)
{
	wire_origin = r.u32();
	target = r.i32();
	name = r.str();
	payload = r.str();
	if (r.ok() && r.remaining() == 0 && WorldEventReservations::valid_name(name.data(), name.size()) && payload.size() <= kMaxPayload)
		return true;
	++g_stats.drop_invalid;
	if (lua_errors::line_allowed(g_stats.drop_invalid, kLogBurst))
		::Msg("! [coop] malformed script event from #%u dropped", from);
	return false;
}

bool recently_left(s32 target)
{
	if (target <= 0 || target >= s32(kMaxPeerSlots))
	{
		return false;
	}
	const auto& left_at = g_stats.peer_left_at[target];
	if (!left_at)
	{
		return false;
	}
	constexpr u64 kRecentDepartureMs = 1000;
	const u64 now_ms = mgr().now_ms();
	return now_ms >= *left_at && now_ms - *left_at < kRecentDepartureMs;
}

// The world server (the host's process): a player's event. The host player's comes from peer 0 over the internal
// channel (his coop.send_event to 0); the Lua of the host's process is the world server's and the host player's at once,
// so an event to 0 from either side is one delivery there, with from = 0.
void server_on_script_event(PeerId from, Reader& r)
{
	PeerId wire_origin = kInvalidPeer;
	s32 target = kTargetAll;
	std::string name, payload;
	if (!read_event(from, r, wire_origin, target, name, payload) || !decides_world())
		return;
	// Players can send after loading. A joined connection without a player can report immediately.
	const Session& session = mgr().session();
	const bool player = session.peer(from) != nullptr;
	const bool bridge = from != kHostPeer && !player && session.joined(from);
	const bool ready = from == kHostPeer ? session.local() != nullptr :
	    bridge || (player && !sync::host_peer_joining(from));
	if (!ready)
	{
		++g_stats.drop_not_ready;
		if (lua_errors::line_allowed(g_stats.drop_not_ready, kLogBurst))
			::Msg("! [coop] script event '%s' from #%u dropped: sender is not in the world yet", name.c_str(), from);
		return;
	}
	if (g_world_events.blocks_relay(bridge, name))
	{
		++g_stats.drop_world_only;
		if (lua_errors::line_allowed(g_stats.drop_world_only, kLogBurst))
			::Msg("! [coop] world-only script event '%s' from #%u dropped", name.c_str(), from);
		return;
	}
	// the wire origin of a client is never trusted. What a map server tells a player, the world tells him: he knows no other process.
	const PeerId origin = bridge ? kHostPeer : from;
	++g_stats.received;
	if (target == kTargetAll)
	{
		if (bridge)
		{
			// A map server's "everybody" is the players (its flush_outbox never sends -1: it gives each player his
			// own copy). Never the other map servers: they would take the copy, origin 0, as the world's word.
			for (const PeerInfo& p : session.peers())
				host_relay(origin, s32(p.id), name, payload, from);
		}
		else
			host_relay(origin, target, name, payload, from);
		if (from != kHostPeer) // the host player's own event to everybody else: not back to the Lua that sent it
			deliver_later(from, std::move(name), std::move(payload));
	}
	else if (target == s32(kHostPeer))
		deliver_later(from, std::move(name), std::move(payload));
	else if (target < 0 || PeerId(target) == from || !mgr().session().peer(PeerId(target)))
	{
		if (PeerId(target) != from && recently_left(target))
		{
			++g_stats.drop_recent_departure;
			if (lua_errors::line_allowed(g_stats.drop_recent_departure, kLogBurst))
			{
				::Msg("[coop] script event '%s' from #%u to #%d dropped: player recently left",
				    name.c_str(), from, target);
			}
			return;
		}
		++g_stats.drop_invalid;
		if (lua_errors::line_allowed(g_stats.drop_invalid, kLogBurst))
			::Msg("! [coop] script event '%s' from #%u to #%d dropped: no such player", name.c_str(), from, target);
	}
	else
		host_relay(origin, target, name, payload, from);
}

// A client: an event the world server relays. In the host's process the world server delivered every event its
// Lua is to get already (server_on_script_event): the copy a broadcast puts on the internal channel is not delivered
// twice, only a remote client takes it.
void client_on_script_event(PeerId from, Reader& r)
{
	PeerId wire_origin = kInvalidPeer;
	s32 target = kTargetAll;
	std::string name, payload;
	if (!read_event(from, r, wire_origin, target, name, payload) || !net::client())
		return;
	if (from != kHostPeer)
		return; // star topology: everything comes through the host
	++g_stats.received;
	deliver_later(wire_origin, std::move(name), std::move(payload));
}

// A client sends events only as fast as the host takes them (kClientRateRules ScriptEvent): the
// host drops what exceeds its limit and the sender never learns of it, so an event over it waits here for a later frame
// instead (send_event refuses only when this queue is full).
limits::Pacer g_pacer;

void flush_outbox()
{
	if (g_outbox.empty())
		return;
	const bool host = decides_world();
	const bool client = mgr().is_live_client();
	while (!g_outbox.empty())
	{
		if (client && !g_pacer.take(Msg::ScriptEvent, mgr().now_ms()))
		{
			++g_stats.send_held; // the rest goes in a later frame, in order
			break;
		}
		Outgoing o = std::move(g_outbox.front());
		g_outbox.pop_front();
		if (!host && !client)
		{
			++g_stats.send_rejected; // session ended or left the world before the frame
			continue;
		}
		Writer w(o.name.size() + o.payload.size() + 16);
		write_event(w, mgr().self(), o.target, o.name, o.payload);
		if (host)
		{
			// to every other player, the host player being the sender; to 0, over the internal channel to the
			// world server, which delivers it to the one Lua of the host's process (server_on_script_event)
			if (o.target == kTargetAll)
				net::host_broadcast(Msg::ScriptEvent, w, Lane::Reliable, kHostPeer);
			else if (o.target == s32(kHostPeer))
				net::client_send(Msg::ScriptEvent, w);
			else if (mgr().session().peer(PeerId(o.target)) || mapserver::is_bridge(PeerId(o.target)))
				net::host_send(PeerId(o.target), Msg::ScriptEvent, w);
			else
			{
				++g_stats.send_rejected; // the player left meanwhile
				continue;
			}
		}
		else if (o.target == kTargetAll && net::client() && mode().leads_level())
		{
			// "everybody" of a map server is the players of its level; the world relays each, it has no path of its own to them
			for (const PeerInfo& p : mgr().session().peers())
			{
				Writer one(o.name.size() + o.payload.size() + 16);
				write_event(one, mgr().self(), s32(p.id), o.name, o.payload);
				net::client_send(Msg::ScriptEvent, one);
			}
		}
		else
			net::client_send(Msg::ScriptEvent, w);
		++g_stats.sent;
	}
}

void deliver_inbox()
{
	PROF_EVENT("coop/coop_script/deliver_inbox");
	u32 budget = kDeliverPerFrame;
	const u64 now = mgr().now_ms();
	while (!g_inbox.empty() && budget-- > 0)
	{
		Incoming e = std::move(g_inbox.front());
		g_inbox.pop_front();
		g_inbox_bytes -= e.name.size() + e.payload.size();
		if (limits::event_stale(now, e.t_ms, g_lua_back_ms, kStaleMs))
		{
			++g_stats.drop_stale;
			++g_lost_events;
			if (lua_errors::line_allowed(g_stats.drop_stale, kLogBurst))
				::Msg("! [coop] script event '%s' from #%u is too old, dropped", e.name.c_str(), e.from);
			continue;
		}
		g_delivering = e.tick; // coop.event_tick() names this event's arrival while Lua handles it
		const bool ok = call_lua("on_event", [&e](lua_State* L)
		{
			lua_pushlstring(L, e.name.data(), e.name.size());
			lua_pushlstring(L, e.payload.data(), e.payload.size());
			lua_pushnumber(L, lua_Number(e.from));
			return 3;
		});
		g_delivering = 0;
		if (ok)
			++g_stats.delivered;
	}
}

void deliver_chat()
{
	PROF_EVENT("coop/coop_script/deliver_chat");
	const u64 now = mgr().now_ms();
	while (!g_chat.empty())
	{
		ChatLine c = std::move(g_chat.front());
		g_chat.pop_front();
		if (now - c.t_ms > kStaleMs)
		{
			++g_stats.drop_stale;
			continue;
		}
		if (call_lua("on_chat", [&c](lua_State* L)
		{
			lua_pushlstring(L, c.nick.data(), c.nick.size());
			lua_pushlstring(L, c.text.data(), c.text.size());
			if (c.from == kInvalidPeer)
				lua_pushnil(L);
			else
				lua_pushnumber(L, lua_Number(c.from));
			return 3;
		}))
			++g_stats.chat_delivered;
	}
}

void push_engine_event(EngineEvent&& e)
{
	if (g_engine.size() >= kMaxEngineEvents)
	{
		// A dropped event is not sent again (Lua re-reads the state, e.g. coop.checkpoint.get): say which.
		++g_stats.engine_dropped;
		++g_lost_events;
		if (lua_errors::line_allowed(g_stats.engine_dropped, kLogBurst))
			::Msg("! [coop] engine event queue full (%u): '%s' dropped", u32(kMaxEngineEvents), g_engine.front().name.c_str());
		g_engine.pop_front();
	}
	e.t_ms = mgr().now_ms();
	g_engine.push_back(std::move(e));
	++g_stats.engine_events;
}

void deliver_engine()
{
	PROF_EVENT("coop/coop_script/deliver_engine");
	const u64 now = mgr().now_ms();
	while (!g_engine.empty())
	{
		EngineEvent e = std::move(g_engine.front());
		g_engine.pop_front();
		if (limits::event_stale(now, e.t_ms, g_lua_back_ms, kStaleMs))
		{
			++g_stats.engine_dropped;
			++g_lost_events;
			continue;
		}
		const bool ok = send_script_callback(e.name.c_str(), [&e](lua_State* L)
		{
			for (const CallbackArg& a : e.args)
			{
				switch (a.kind)
				{
				case CallbackArg::Bool: lua_pushboolean(L, a.i != 0 ? 1 : 0); break;
				case CallbackArg::Int: lua_pushinteger(L, lua_Integer(a.i)); break;
				case CallbackArg::Str: lua_pushlstring(L, a.s.data(), a.s.size()); break;
				case CallbackArg::Nil:
				default: lua_pushnil(L); break;
				}
			}
			return int(e.args.size());
		});
		if (ok)
			++g_stats.engine_delivered;
	}
}

// What a queue dropped is not sent again. The ones that fell through are told in one number when the
// queues have run dry, so a script with a resync of its own (coop_tasks) asks for it: coop_events_lost(count).
void deliver_lost()
{
	if (!g_lost_events || !g_inbox.empty() || !g_engine.empty())
		return;
	const u32 lost = g_lost_events;
	g_lost_events = 0;
	send_script_callback("coop_events_lost", [lost](lua_State* L)
	{
		lua_pushnumber(L, lua_Number(lost));
		return 1;
	});
}

// --- the `coop` namespace ---------------------------------------------------------------------

// public API: Lua registration exports this as coop.is_active.
bool l_is_active() { return mgr().active(); }
// public API: Lua registration exports this as coop.is_host.
bool l_is_host() { return mgr().is_host(); }
// public API: Lua registration exports this as coop.is_client.
bool l_is_client() { return mgr().is_client(); }
// Host, or client that finished loading the host's world.
// public API: Lua registration exports this as coop.is_live.
bool l_is_live() { return net::live(); }

int l_self_id()
{
	if (!mgr().active())
		return -1;
	const PeerId self = mgr().self();
	return self == kInvalidPeer ? -1 : int(self);
}

// A number 0 .. 0xffffffff, fractions kept (each caller checks its own range and wholeness).
bool arg_id(lua_State* L, int idx, lua_Number& out) { return lua_api::arg_number_in(L, idx, 0.0, double(0xffffffffu), out); }

// Whether the host's seat is a player (xrCoop/coop_roster.h). A host knows its own (a dedicated host's is not), a client from peer 0's
// row (Welcome flags HostSeatPlays); a session with no row 0 (a map server's) counts as an ordinary host. The rule of
// roster::host_plays_in, read from the session's own row 0 without copying its rows.
bool host_seat_plays()
{
	if (decides_world())
		return mode().actor_is_player();
	const PeerInfo* host = mgr().session().peer(kHostPeer);
	return host ? host->plays : true;
}

// This machine's own row for the roster rules: it plays unless it is a host whose seat does not; a client holds the host's rights when
// the host's PeerList says so (Session::self_host_rights).
PeerInfo self_row(PeerId self)
{
	PeerInfo me;
	me.id = self;
	me.state = PeerState::Joined;
	me.plays = !decides_world() || mode().actor_is_player();
	me.host_rights = mgr().session().self_host_rights();
	return me;
}

// The `mstate` of a row of coop.players(): the movement flags (actor EMoveCommand: crouch, slow walk, sprint, jump, fall ...;
// the 16 bits a PlayerState carries) of that player's latest snapshot, on a machine that holds his body: our own actor while it is a
// player (mode().actor_is_player()), another player's character once a state of his drove it here (players::avatar_view; the state
// it was last driven with, players::avatar_mstate). False elsewhere (a server's world has no body of his, a body never driven): the row
// has no mstate. The cover and the progress scripts read it for the stance and the jumps.
bool row_mstate(bool own, u16 avatar, u32& out)
{
	if (own)
	{
		const CActor* a = g_pGameLevel ? smart_cast<CActor*>(Level().CurrentEntity()) : nullptr;
		if (!a || !mode().actor_is_player())
			return false;
		out = a->MovingState() & 0xffff;
		return true;
	}
	float yaw = 0.f, pitch = 0.f;
	if (avatar == coop::kNoId || !players::avatar_view(avatar, yaw, pitch))
		return false;
	out = players::avatar_mstate(avatar);
	return true;
}

// coop.players() -> { {id=, nick=, avatar_id= (local numbering, nil if unknown), rtt=, loss= (0..1, the transport's
// smoothed packet loss; 0 for ourselves), is_self=, is_host= (the host's badge: the playing host's row, or the operator's when the
// host's seat plays no character), mstate= (row_mstate; nil where his body is not here)}, ... } (loss:
// scripts\coop_hud_netgraph). A seat that plays no character (a world server's own) is in no row (coop_roster.h).
int l_players(lua_State* L)
{
	lua_newtable(L);
	if (!mgr().active())
		return 1;
	const PeerId self = mgr().self();
	const bool host_plays = host_seat_plays();
	int index = 0;
	auto push_entry = [L, &index, self, host_plays](const PeerInfo& row, const char* nick, u16 avatar, u32 rtt, float loss)
	{
		const PeerId id = row.id;
		lua_newtable(L);
		lua_pushnumber(L, lua_Number(id));
		lua_setfield(L, -2, "id");
		lua_pushstring(L, nick ? nick : "");
		lua_setfield(L, -2, "nick");
		if (avatar != coop::kNoId)
		{
			lua_pushnumber(L, lua_Number(avatar));
			lua_setfield(L, -2, "avatar_id");
		}
		u32 mstate = 0;
		if (row_mstate(id == self, avatar, mstate))
		{
			lua_pushnumber(L, lua_Number(mstate));
			lua_setfield(L, -2, "mstate");
		}
		lua_pushnumber(L, lua_Number(rtt));
		lua_setfield(L, -2, "rtt");
		lua_pushnumber(L, lua_Number(loss));
		lua_setfield(L, -2, "loss");
		lua_pushboolean(L, id == self);
		lua_setfield(L, -2, "is_self");
		lua_pushboolean(L, roster::host_badge(row, host_plays));
		lua_setfield(L, -2, "is_host");
		// where he stands: the HUD says so of a player on another level, his markers and distance mean nothing here
		const levels::LevelId level = levels::level_of_player(id);
		if (level != levels::wire::kNoLevel)
		{
			lua_pushnumber(L, lua_Number(level));
			lua_setfield(L, -2, "level");
			lua_pushboolean(L, levels::split() && id != self && level != levels::my_level());
			lua_setfield(L, -2, "elsewhere");
		}
		lua_rawseti(L, -2, ++index);
	};
	const PeerInfo me = self_row(self);
	if (self != kInvalidPeer && roster::listed(me)) // a dedicated host is nobody in the list of the players
		push_entry(me, mgr().nick(), 0, 0, 0.f); // our own actor is always id 0 here
	mgr().session().for_each_joined([&push_entry, self](const PeerInfo& p)
	{
		if (p.id != self && roster::listed(p))
			push_entry(p, p.nick.c_str(), world::avatar_of(p.id), p.rtt_ms, p.packet_loss);
	});
	return 1;
}

// coop.server_link() -> a joined client: { id = 0, nick = the host's, rtt = ms, loss = 0..1 (the transport's smoothed loss), plays = the
// host's seat is a player, operator = this client holds the host's rights } of its connection to the host (the world server); nil on a
// host, a map server and outside a session. The net graph and the test plan take the server's ping from here, not from a row of
// coop.players() (a world server's seat is in no list).
int l_server_link(lua_State* L)
{
	const Manager& m = mgr();
	const PeerInfo* h = net::client() && m.session().role() == Role::Client ? m.session().peer(kHostPeer) : nullptr;
	if (!h)
	{
		lua_pushnil(L);
		return 1;
	}
	lua_newtable(L);
	lua_pushnumber(L, lua_Number(h->id));
	lua_setfield(L, -2, "id");
	lua_pushstring(L, h->nick.c_str());
	lua_setfield(L, -2, "nick");
	lua_pushnumber(L, lua_Number(h->rtt_ms));
	lua_setfield(L, -2, "rtt");
	lua_pushnumber(L, lua_Number(h->packet_loss));
	lua_setfield(L, -2, "loss");
	lua_pushboolean(L, h->plays);
	lua_setfield(L, -2, "plays");
	lua_pushboolean(L, m.session().self_host_rights());
	lua_setfield(L, -2, "operator");
	return 1;
}

// coop.has_host_rights() -> bool: this process is the host (coop.is_host()), or a client the world server made its operator.
int l_has_host_rights(lua_State* L)
{
	lua_pushboolean(L, decides_world() || mgr().session().self_host_rights());
	return 1;
}

// coop.operator_command(line) -> true | false, why ("bad_line", "not_joined", "not_operator"). Sends one console line to the world
// server (Msg::OperatorCommand); the server checks the rights and the line again and answers with the ScriptEvent "coop.op.answer"
// ({ cmd, ok, text }). true says it was sent, not that it ran.
int fail2(lua_State* L, const char* why);
int l_operator_command(lua_State* L)
{
	size_t n = 0;
	const char* s = lua_type(L, 1) == LUA_TSTRING ? lua_tolstring(L, 1, &n) : nullptr;
	if (!s || n == 0 || n > op::kMaxLine)
		return fail2(L, "bad_line");
	const Manager& m = mgr();
	if (!net::client() || m.session().role() != Role::Client)
		return fail2(L, "not_joined");
	if (!m.session().self_host_rights())
		return fail2(L, "not_operator");
	// A line the server would refuse gets no answer. Report that refusal before attempting delivery.
	const std::string line(s, n);
	if (!op::allowed(line))
		return fail2(L, "bad_line");
	if (!mgr().session().send_operator_command(line))
		return fail2(L, "not_joined");
	lua_pushboolean(L, 1);
	return 1;
}

// coop.members() -> host: the players' characters of this world, also of players who left, the host's actor not among them:
// { { id = character, peer = peer | nil, in_world = bool }, ... }
int l_members(lua_State* L)
{
	lua_newtable(L);
	int index = 0;
	for (const join::Member& m : join::host_members())
	{
		lua_newtable(L);
		lua_pushnumber(L, lua_Number(m.id));
		lua_setfield(L, -2, "id");
		if (m.peer != kInvalidPeer)
		{
			lua_pushnumber(L, lua_Number(m.peer));
			lua_setfield(L, -2, "peer");
		}
		lua_pushboolean(L, m.in_world);
		lua_setfield(L, -2, "in_world");
		lua_rawseti(L, -2, ++index);
	}
	return 1;
}

// coop.avatar_of(peer) -> object id (local numbering) of that player's character here, or nil.
int l_avatar_of(lua_State* L)
{
	lua_Number v = 0;
	if (!mgr().active() || !arg_id(L, 1, v))
	{
		lua_pushnil(L);
		return 1;
	}
	const PeerId peer = PeerId(v);
	const u16 id = peer == mgr().self() ? u16(0) : world::avatar_of(peer);
	if (id == coop::kNoId)
		lua_pushnil(L);
	else
		lua_pushnumber(L, lua_Number(id));
	return 1;
}

// coop.peer_of_avatar(obj_id) -> peer id driving that character, or nil (0 = our own actor = self).
int l_peer_of_avatar(lua_State* L)
{
	lua_Number v = 0;
	if (!mgr().active() || !arg_id(L, 1, v) || v > 0xffff)
	{
		lua_pushnil(L);
		return 1;
	}
	const u16 id = u16(v);
	const PeerId peer = id == 0 ? mgr().self() : world::avatar_peer(id);
	if (peer == kInvalidPeer)
		lua_pushnil(L);
	else
		lua_pushnumber(L, lua_Number(peer));
	return 1;
}

// coop.owners_known() -> true once avatar_id / peer_of_avatar cover every player in the
// world (host: always; client: after the host's first AvatarList since it joined), false before and outside a session.
int l_owners_known(lua_State* L)
{
	lua_pushboolean(L, mgr().active() && world::owners_known());
	return 1;
}

// Ids on the wire are in host numbering; only the pair (0, my proxy) differs on a client.
int l_to_host_id(lua_State* L)
{
	lua_Number v = 0;
	if (!arg_id(L, 1, v) || v > 0xffff)
	{
		lua_pushnil(L);
		return 1;
	}
	lua_pushnumber(L, lua_Number(net::client() ? join::to_host(u16(v)) : u16(v)));
	return 1;
}

int l_to_local_id(lua_State* L)
{
	lua_Number v = 0;
	if (!arg_id(L, 1, v) || v > 0xffff)
	{
		lua_pushnil(L);
		return 1;
	}
	lua_pushnumber(L, lua_Number(net::client() ? join::to_local(u16(v)) : u16(v)));
	return 1;
}

int send_fail(lua_State* L, const char* why, PeerId recent_departure = kHostPeer, const char* event = nullptr)
{
	++g_stats.send_rejected;
	if (recent_departure != kHostPeer)
	{
		++g_stats.send_recent_departure;
		if (lua_errors::line_allowed(g_stats.send_recent_departure, kLogBurst))
			::Msg("[coop] coop.send_event refused: player #%u recently left (%s)", recent_departure, event);
	}
	else if (lua_errors::line_allowed(g_stats.send_rejected - g_stats.send_recent_departure, kLogBurst))
		::Msg("! [coop] coop.send_event refused: %s", why);
	lua_pushboolean(L, 0);
	lua_pushstring(L, why);
	return 2;
}

// coop.reserve_world_event(name) -> bool. Reservations can be made before a session starts.
int l_reserve_world_event(lua_State* L)
{
	size_t size = 0;
	const char* name = lua_type(L, 1) == LUA_TSTRING ? lua_tolstring(L, 1, &size) : nullptr;
	lua_pushboolean(L, g_world_events.reserve(name, size) ? 1 : 0);
	return 1;
}

// coop.send_event(name, payload, target) -> true | false, reason
//   name    : 1..64 printable ASCII characters, no spaces
//   payload : string up to 16 KiB (binary safe), nil = ""
//   target  : -1 or nil = every other player, 0 = host, N = player N; the host's process also the bridge of a map server
//             (coop.levels.map_servers); a map server also a player of its level, the world server relays it
int l_send_event(lua_State* L)
{
	if (lua_type(L, 1) != LUA_TSTRING)
		return send_fail(L, "name must be a string");
	size_t name_len = 0;
	const char* name = lua_tolstring(L, 1, &name_len);
	if (!WorldEventReservations::valid_name(name, name_len))
		return send_fail(L, "bad name (1..64 printable characters, no spaces)");

	size_t payload_len = 0;
	const char* payload = "";
	if (!lua_isnoneornil(L, 2))
	{
		if (!lua_isstring(L, 2))
			return send_fail(L, "payload must be a string");
		payload = lua_tolstring(L, 2, &payload_len);
	}
	if (payload_len > kMaxPayload)
		return send_fail(L, "payload is larger than 16 KiB");

	s32 target = kTargetAll;
	if (!lua_isnoneornil(L, 3))
	{
		if (lua_type(L, 3) != LUA_TNUMBER)
			return send_fail(L, "target must be a number");
		const lua_Number t = lua_tonumber(L, 3);
		if (!std::isfinite(t) || t > (std::numeric_limits<s32>::max)() || std::trunc(t) != t)
			return send_fail(L, "bad target");
		if (t < -1 || (t > lua_Number(kMaxPlayers) && !mapserver::is_bridge(PeerId(t))))
			return send_fail(L, "bad target");
		target = s32(t);
	}

	const bool host = decides_world();
	if (!host && !mgr().is_live_client())
		return send_fail(L, "not in a co-op world"); // the sender must be in the world
	// in the host's process 0 is the world server and the host player at once (one Lua): an event to 0 goes over
	// the internal channel and comes back to this Lua with from = 0, as a client's event to the host does there.
	const bool to_own_world = host && target == s32(kHostPeer);
	const PeerId self = mgr().self();
	if (target != kTargetAll && PeerId(target) == self && !to_own_world)
		return send_fail(L, "target is this machine");
	const bool to_map_server = host && target > 0 && mapserver::is_bridge(PeerId(target));
	// A session that leads a level for the world does not list the world's decider.
	const bool to_the_world = target == s32(kHostPeer) && net::client() && mode().leads_level();
	if (target != kTargetAll && !to_own_world && !to_map_server && !to_the_world && !mgr().session().peer(PeerId(target)))
	{
		// A queued Lua reply may outlive the recipient's slot. Retrying could address its next occupant.
		if (recently_left(target))
		{
			return send_fail(L, "no such player", PeerId(target), name);
		}
		return send_fail(L, "no such player");
	}
	if (g_outbox.size() >= kMaxOutbox)
		return send_fail(L, "send queue is full");

	Outgoing o;
	o.target = target;
	o.name.assign(name, name_len);
	o.payload.assign(payload, payload_len);
	g_outbox.push_back(std::move(o));
	lua_pushboolean(L, 1);
	return 1;
}

// coop.send_chat(text) -> bool. Same as the coop_chat console command.
int l_send_chat(lua_State* L)
{
	size_t len = 0;
	const char* text = lua_type(L, 1) == LUA_TSTRING ? lua_tolstring(L, 1, &len) : nullptr;
	if (!text || !len || len > 512 || !mgr().session().is_active())
	{
		lua_pushboolean(L, 0);
		return 1;
	}
	mgr().send_chat(text);
	lua_pushboolean(L, 1);
	return 1;
}

int l_plugin_chat_broadcast(lua_State* L)
{
    const char* error = nullptr;
    size_t size = 0;
    const char* text = lua_type(L, 1) == LUA_TSTRING
        ? lua_tolstring(L, 1, &size)
        : nullptr;

    constexpr size_t kMaxPluginChatBytes = 512;

    if (!dedicated::on() || !net::host() || !mgr().session().is_active())
        error = "server_inactive";
    else if (!text || size == 0 || std::memchr(text, '\0', size))
        error = "invalid_text";
    else if (size > kMaxPluginChatBytes)
        error = "text_too_long";

    if (error)
    {
        lua_pushboolean(L, 0);
        lua_pushstring(L, error);
        return 2;
    }

    mgr().send_chat(text);
    lua_pushboolean(L, 1);
    return 1;
}

int l_plugin_register_command(lua_State* L)
{
	size_t size = 0;
	const char* text = lua_type(L, 1) == LUA_TSTRING ? lua_tolstring(L, 1, &size) : nullptr;
	if (!dedicated::on() || !net::host() || !mgr().session().is_active() || !text || size == 0 || size > 32)
	{
		lua_pushboolean(L, 0);
		return 1;
	}
	const char* access = lua_isnoneornil(L, 2) ? "player" : lua_type(L, 2) == LUA_TSTRING ? lua_tostring(L, 2) : "";
	const bool operator_only = std::strcmp(access, "operator") == 0;
	const std::string name(text, size);
	const bool valid = std::all_of(name.begin(), name.end(), [](char ch)
	{
		return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
	});
	if (!valid || (!operator_only && std::strcmp(access, "player") != 0) ||
	    g_plugin_command_serial == 0xffffffffu || g_plugin_commands.count(name))
		lua_pushboolean(L, 0);
	else
	{
		const u32 token = ++g_plugin_command_serial;
		g_plugin_commands.emplace(name, PluginCommand{token, operator_only});
		lua_pushnumber(L, token);
	}
	return 1;
}

int l_plugin_unregister_command(lua_State* L)
{
	size_t size = 0;
	const char* name = lua_type(L, 1) == LUA_TSTRING ? lua_tolstring(L, 1, &size) : nullptr;
	u32 token = 0;
	if (dedicated::on() && net::host() && mgr().session().is_active() && name && size > 0 && size <= 32 &&
	    lua_api::arg_whole_u32(L, 2, 0xffffffffu, token))
	{
		const auto it = g_plugin_commands.find(std::string(name, size));
		if (it != g_plugin_commands.end() && it->second.token == token)
		{
			g_plugin_commands.erase(it);
			lua_pushboolean(L, 1);
			return 1;
		}
	}
	lua_pushboolean(L, 0);
	return 1;
}

int l_plugin_chat_history(lua_State* L)
{
    size_t limit = kPluginChatHistoryCapacity;

    if (!lua_isnoneornil(L, 1))
    {
        if (lua_type(L, 1) != LUA_TNUMBER)
            return luaL_argerror(L, 1, "expected an integer from 0 to 128");

        const lua_Number requested = lua_tonumber(L, 1);
        if (!(requested >= 0 && requested <= kPluginChatHistoryCapacity))
            return luaL_argerror(L, 1, "expected an integer from 0 to 128");

        limit = static_cast<size_t>(requested);
        if (requested != static_cast<lua_Number>(limit))
            return luaL_argerror(L, 1, "expected an integer from 0 to 128");
    }

    lua_newtable(L);

    if (!dedicated::on() || !net::host() || !mgr().session().is_active())
        return 1;

    const size_t count = std::min(limit, g_plugin_chat_history.size());
    const size_t first = g_plugin_chat_history.size() - count;

    for (size_t i = 0; i < count; ++i)
    {
        const ChatLine& line = g_plugin_chat_history[first + i];

        lua_newtable(L);
        lua_api::set_str(L, "nick", line.nick);
        lua_api::set_str(L, "text", line.text);
        lua_api::set_num(L, "time_ms", static_cast<lua_Number>(line.t_ms));
        lua_rawseti(L, -2, static_cast<int>(i + 1));
    }

    return 1;
}



// --- session stash and the refusal window -------------------------------------------------------

constexpr size_t kMaxStashTotal = 1024 * 1024;

// Frame pump for work that must go on while the manager is Off (it does not run Manager::frame then):
// showing a refusal in the main menu and dropping the stash once the session has ended.
class UiPump : public pureFrame
{
public:
	void _BCL OnFrame() override;
};

UiPump g_pump;
bool g_pump_on = false;

void pump_sync()
{
	const bool need = g_reject.pending || g_end.pending || !g_stash.empty() || g_menu.pending;
	if (need && !g_pump_on)
	{
		Device.seqFrame.Add(&g_pump, REG_PRIORITY_LOW);
		g_pump_on = true;
	}
	else if (!need && g_pump_on)
	{
		Device.seqFrame.Remove(&g_pump); // deferred by CRegistrator when called from inside OnFrame
		g_pump_on = false;
	}
}

void stash_clear()
{
	g_stash.clear();
	g_stash_bytes = 0;
}

// coop.stash_set(key, value) -> bool. Keeps a string for this machine until the co-op session ends (level
// loads and Lua state rebuilds included). value nil removes the key. Key: 1..64 printable characters.
int l_stash_set(lua_State* L)
{
	size_t key_len = 0;
	const char* key = lua_type(L, 1) == LUA_TSTRING ? lua_tolstring(L, 1, &key_len) : nullptr;
	if (!key || !WorldEventReservations::valid_name(key, key_len) || !mgr().active())
	{
		lua_pushboolean(L, 0);
		return 1;
	}
	const std::string k(key, key_len);
	auto it = g_stash.find(k);
	if (lua_isnoneornil(L, 2))
	{
		if (it != g_stash.end())
		{
			g_stash_bytes -= it->second.size();
			g_stash.erase(it);
		}
		pump_sync();
		lua_pushboolean(L, 1);
		return 1;
	}
	if (lua_type(L, 2) != LUA_TSTRING)
	{
		lua_pushboolean(L, 0);
		return 1;
	}
	size_t len = 0;
	const char* value = lua_tolstring(L, 2, &len);
	const size_t old = it != g_stash.end() ? it->second.size() : 0;
	if (len > kMaxStashValue || (it == g_stash.end() && g_stash.size() >= kMaxStashKeys) ||
	    g_stash_bytes - old + len > kMaxStashTotal)
	{
		lua_pushboolean(L, 0);
		return 1;
	}
	g_stash[k].assign(value, len);
	g_stash_bytes = g_stash_bytes - old + len;
	pump_sync();
	lua_pushboolean(L, 1);
	return 1;
}

// coop.stash_get(key) -> string or nil (always nil outside a session).
int l_stash_get(lua_State* L)
{
	size_t key_len = 0;
	const char* key = lua_type(L, 1) == LUA_TSTRING ? lua_tolstring(L, 1, &key_len) : nullptr;
	if (!key || !mgr().active())
	{
		lua_pushnil(L);
		return 1;
	}
	const auto it = g_stash.find(std::string(key, key_len));
	if (it == g_stash.end())
		lua_pushnil(L);
	else
		lua_pushlstring(L, it->second.data(), it->second.size());
	return 1;
}

// coop.world_epoch() -> number, or nil outside a session. Build 56: the number of the world this machine is in (a client:
// the one its session told the host; the world server: the one it runs). A load that continues a world keeps what a script
// stashed for it under this number (coop_mods_pdata), and the script reads it back only in that world.
int l_world_epoch(lua_State* L)
{
	if (!mgr().active())
	{
		lua_pushnil(L);
		return 1;
	}
	const u32 epoch = net::client() ? mgr().session().world_epoch() : join::host_world_epoch();
	lua_pushnumber(L, lua_Number(epoch));
	return 1;
}

// coop.condition_carried() -> bool. Build 56: true on a client whose condition in this world (wounds, alcohol, boosters
// with their seconds ...) is the one this process held through the load (players::condition_carry_take). The scripts'
// own booster list is then not applied on top (coop_core_player): the engine's is the exact one.
int l_condition_carried(lua_State* L)
{
	lua_pushboolean(L, mgr().active() && players::condition_carried() ? 1 : 0);
	return 1;
}

// coop.event_tick() -> arrival, now (xrCoop/coop_item_rider_rules.h): `arrival` is the tick of the event
// coop_main.on_event is delivering (now, outside one), `now` the latest tick. They only order: coop.released_after
// compares them with the releases of entities here (scripts\coop_mods_item_state).
int l_event_tick(lua_State* L)
{
	const u64 now = g_tick.load();
	const u64 at = g_delivering.load();
	lua_pushnumber(L, lua_Number(at ? at : now));
	lua_pushnumber(L, lua_Number(now));
	return 2;
}

// coop.released_after(local_id, tick) -> bool: this process released the entity under that id after `tick` (a tick of
// coop.event_tick). Bad arguments: false.
int l_released_after(lua_State* L)
{
	bool after = false;
	if (lua_type(L, 1) == LUA_TNUMBER && lua_type(L, 2) == LUA_TNUMBER)
	{
		const double id = lua_tonumber(L, 1), tick = lua_tonumber(L, 2);
		if (riders::valid_id(id) && riders::valid_tick(tick))
		{
			std::lock_guard<std::mutex> lock(g_release_lock);
			after = g_releases.released_after(u16(id), u64(tick));
		}
	}
	lua_pushboolean(L, after ? 1 : 0);
	return 1;
}

// coop.release_serial() -> n: how many releases this process noted for coop.released_after; it only grows. Only a noted
// release changes an answer of coop.released_after from false to true, so while n stands still every false answer stands
// (scripts\coop_mods_item_state asks it about its walked items only after n moved).
int l_release_serial(lua_State* L)
{
	u64 serial = 0;
	{
		std::lock_guard<std::mutex> lock(g_release_lock);
		serial = g_release_serial;
	}
	lua_pushnumber(L, lua_Number(serial));
	return 1;
}

// A dialog can be opened: CurrentDialogHolder() is the main menu when it is active, else the game HUD.
bool ui_ready()
{
	if (!g_pGamePersistent || Device.dwPrecacheFrame)
		return false;
	CMainMenu* menu = MainMenu();
	if (menu && menu->IsActive())
		return true;
	return g_pGameLevel && g_actor && CurrentGameUI();
}

// The way out of a world is over: the level is gone and the main menu stands. ui_ready() is true long before that, in the level
// that is about to go.
bool back_in_main_menu()
{
	if (!g_pGamePersistent || g_pGameLevel || Device.dwPrecacheFrame)
		return false;
	CMainMenu* menu = MainMenu();
	return menu && menu->IsActive();
}

void set_list(lua_State* L, const char* name, const std::vector<std::string>& v)
{
	lua_newtable(L);
	int i = 0;
	for (const std::string& s : v)
	{
		lua_pushlstring(L, s.data(), s.size());
		lua_rawseti(L, -2, ++i);
	}
	lua_setfield(L, -2, name);
}

// coop_ui.on_rejected{ reason, code, text, missing, extra, differ, missing_total, extra_total, differ_total,
//   key_path, log_path }
void deliver_rejection()
{
	Rejection r = std::move(g_reject);
	g_reject = Rejection();
	string_path key_path;
	FS.update_path(key_path, "$app_data_root$", "coop_player.key");
	const std::string key(key_path);
	const std::string log_path(xrLogger::GetLogPath());
	const bool ok = call_module("coop_ui", "on_rejected", [&r, &key, &log_path](lua_State* L)
	{
		lua_newtable(L);
		lua_api::set_str(L, "reason", std::string(reject_reason_name(r.reason)));
		lua_api::set_num(L, "code", lua_Number(u8(r.reason)));
		lua_api::set_str(L, "text", r.text);
		set_list(L, "missing", r.missing);
		set_list(L, "extra", r.extra);
		set_list(L, "differ", r.differ);
		lua_api::set_num(L, "missing_total", lua_Number(r.missing_total));
		lua_api::set_num(L, "extra_total", lua_Number(r.extra_total));
		lua_api::set_num(L, "differ_total", lua_Number(r.differ_total));
		lua_api::set_str(L, "key_path", key);
		lua_api::set_str(L, "log_path", log_path);
		return 1;
	});
	if (ok)
	{
		++g_ui.shown;
		::Msg("[coop] host refusal (%s) shown on screen", reject_reason_name(r.reason));
	}
	else
		++g_ui.failed; // logged by call_module; the log already has the full diff
}

void deliver_end_notice()
{
	const EndNotice n = std::move(g_end);
	g_end = EndNotice();
	call_module("coop_ui", "on_session_end", [&n](lua_State* L)
	{
		lua_newtable(L);
		lua_api::set_str(L, "code", n.code);
		lua_api::set_str(L, "text", n.text);
		return 1;
	});
}

// --- co-op menu ----------------------------------------------------------------------------------

void menu_error(const char* code, const std::string& text, bool by_user)
{
	g_menu.last_error = text;
	g_menu.last_code = code ? code : "";
	g_menu.last_by_user = by_user;
	g_menu.last_ms = mgr().now_ms();
}

void menu_clear_error()
{
	g_menu.last_error.clear();
	g_menu.last_code.clear();
	g_menu.last_by_user = false;
	g_menu.last_ms = 0;
	g_menu.rejected_ms = 0;
}

void menu_cancel_pending(const char* why)
{
	if (!g_menu.pending)
		return;
	g_menu.pending = false;
	g_menu.ready_since = 0;
	if (why)
		::Msg("[coop] hosting after loading cancelled: %s", why);
	pump_sync();
}

// In a level with ALife and a living actor; quiet version of join::host_can_start (that one logs).
bool level_ready_for_host()
{
	if (!g_pGameLevel || !g_actor || Device.dwPrecacheFrame || !ai().get_alife())
		return false;
	return g_actor->g_Alive();
}

bool menu_start_host(u16 port, std::string& why)
{
	if (mgr().active())
	{
		why = "already in a co-op session";
		return false;
	}
	if (!level_ready_for_host())
	{
		why = "no game is loaded: load a save or start a new game first";
		return false;
	}
	menu_clear_error();
	if (!mgr().start_host(port))
	{
		string256 text;
		xr_sprintf(text, "could not host on port %u (is it used by another program?), see the log", u32(port));
		why = text;
		menu_error("start", why, false);
		return false;
	}
	note_start(nullptr, port);
	return true;
}

// Frame pump part: host once a world newer than the request is up and has settled.
void menu_pending_frame()
{
	if (!g_menu.pending)
		return;
	const u64 now = mgr().now_ms();
	if (mgr().active())
	{
		menu_cancel_pending("a session is already running");
		return;
	}
	// pending-host clock: choosing faction and gear in the new game screen can take over 15 min, and the session must still open
	// then. The main menu up is the start flow, not a forgotten request: no clock there.
	CMainMenu* pending_menu = MainMenu();
	if (pending_menu && pending_menu->IsActive())
		g_menu.pending_ms = now; // pending-host clock: counts from the moment the main menu is gone
	if (now - g_menu.pending_ms > kPendingMaxMs)
	{
		menu_cancel_pending("no game was loaded within 15 minutes");
		return;
	}
	if (join::world_generation() == g_menu.pending_gen || !level_ready_for_host())
	{
		g_menu.ready_since = 0;
		return;
	}
	if (!g_menu.ready_since)
	{
		g_menu.ready_since = now;
		return;
	}
	if (now - g_menu.ready_since < kPendingSettleMs)
		return;
	const u16 port = g_menu.pending_port;
	g_menu.pending = false;
	g_menu.ready_since = 0;
	std::string why;
	if (menu_start_host(port, why))
		::Msg("[coop] the game is loaded: hosting on port %u as requested from the menu", u32(port));
	else
		::Msg("! [coop] hosting after loading failed: %s", why.c_str());
}

void _BCL UiPump::OnFrame()
{
	menu_pending_frame();
	if (!g_stash.empty() && !mgr().active())
	{
		stash_clear();
		++g_ui.stash_cleared;
	}
	if (g_reject.pending)
	{
		if (mgr().now_ms() - g_reject.t_ms > kRejectWaitMs)
		{
			++g_ui.expired;
			::Msg("! [coop] host refusal (%s) was not shown: no menu or game screen for %u s",
			    reject_reason_name(g_reject.reason), u32(kRejectWaitMs / 1000));
			g_reject = Rejection();
		}
		else if (ui_ready())
			deliver_rejection();
	}
	if (g_end.pending && back_in_main_menu())
		deliver_end_notice();
	pump_sync();
}

void copy_capped(const std::vector<std::string>& from, std::vector<std::string>& to, u32& total)
{
	total = u32(from.size());
	to.assign(from.begin(), from.begin() + ptrdiff_t(from.size() < kMaxListed ? from.size() : kMaxListed));
}

// --- co-op menu: Lua side ------------------------------------------------------------------------

// Port argument: nil/none -> kDefaultPort, else an integer 1..65535; false if invalid.
bool arg_port(lua_State* L, int idx, u16& port)
{
	if (lua_isnoneornil(L, idx))
	{
		port = kDefaultPort;
		return true;
	}
	double v = 0.0;
	if (!lua_api::arg_whole(L, idx, 1.0, 65535.0, v))
		return false;
	port = u16(v);
	return true;
}

int fail2(lua_State* L, const char* why)
{
	lua_pushboolean(L, 0);
	lua_pushstring(L, why);
	return 2;
}

// coop.session_info() -> { phase, active, host, client, live, self_id, nick, port, address, players = { {id, nick, rtt, loss, joined,
// is_self, is_host, address}, ... }, max_players, default_port, last_error, last_error_code, last_error_age, last_by_user,
// pending_host, pending_age } (fields that do not apply are absent). Never fails, works in the main menu.
int l_session_info(lua_State* L)
{
	const Manager& m = mgr();
	const u64 now = m.now_ms();
	lua_newtable(L);
	lua_api::set_str(L, "phase", std::string(phase_name(m.phase())));
	lua_api::set_bool(L, "active", m.active());
	lua_api::set_bool(L, "host", decides_world());
	lua_api::set_bool(L, "client", net::client());
	lua_api::set_bool(L, "live", net::live());
	lua_api::set_num(L, "self_id", m.active() && m.self() != kInvalidPeer ? lua_Number(m.self()) : lua_Number(-1));
	lua_api::set_str(L, "nick", std::string(m.nick()));
	// the session's seats, the mode's number (co-op 8, the server 16): a host's own config, a client's Welcome. Nil outside a
	// session and before the Welcome: the scripts say their own then (coop_menu.max_players)
	if (const u32 seats = m.active() ? m.session().max_players() : 0)
		lua_api::set_num(L, "max_players", lua_Number(seats));
	lua_api::set_num(L, "default_port", lua_Number(kDefaultPort));
	if (m.active() && g_menu.port)
		lua_api::set_num(L, "port", lua_Number(g_menu.port));
	if (net::client() && !g_menu.address.empty())
		lua_api::set_str(L, "address", g_menu.address);
	if (!g_menu.last_error.empty())
	{
		lua_api::set_str(L, "last_error", g_menu.last_error);
		lua_api::set_str(L, "last_error_code", g_menu.last_code);
		lua_api::set_num(L, "last_error_age", lua_Number(now - g_menu.last_ms));
		lua_api::set_bool(L, "last_by_user", g_menu.last_by_user);
	}
	if (g_menu.pending)
	{
		lua_api::set_num(L, "pending_host", lua_Number(g_menu.pending_port));
		lua_api::set_num(L, "pending_age", lua_Number(now - g_menu.pending_ms));
	}

	// players: this machine first, then the session's peers (client: host + the PeerList)
	lua_newtable(L);
	int index = 0;
	const bool host_plays = m.active() && host_seat_plays();
	auto push_player = [L, &index, host_plays](const PeerInfo& row, const char* nick, u32 rtt, float loss, bool joined, bool self,
	                       const char* address)
	{
		const PeerId id = row.id;
		lua_newtable(L);
		lua_api::set_num(L, "id", lua_Number(id));
		lua_api::set_str(L, "nick", std::string(nick ? nick : ""));
		lua_api::set_num(L, "rtt", lua_Number(rtt));
		lua_api::set_num(L, "loss", lua_Number(loss));
		lua_api::set_bool(L, "joined", joined);
		lua_api::set_bool(L, "is_self", self);
		lua_api::set_bool(L, "is_host", roster::host_badge(row, host_plays)); // coop_roster.h
		if (address && *address)
			lua_api::set_str(L, "address", std::string(address));
		lua_rawseti(L, -2, ++index);
	};
	if (m.active())
	{
		const PeerId self = m.self();
		const PeerInfo me = self_row(self);
		if (self != kInvalidPeer && roster::listed(me)) // a world server's own seat is no player (coop_roster.h)
			push_player(me, m.nick(), 0, 0.f, true, true, nullptr);
		m.session().for_each_joined([&push_player, self](const PeerInfo& p)
		{
			if (p.id != self && roster::listed(p))
				push_player(p, p.nick.c_str(), p.rtt_ms, p.packet_loss, p.state == PeerState::Joined, false,
				    decides_world() ? p.address.c_str() : nullptr);
		});
	}
	lua_setfield(L, -2, "players");
	return 1;
}

// coop.prepare_session(): the co-op window is open, a session may start from it (Manager::prepare_session). Nothing to return.
int l_prepare_session(lua_State*)
{
	mgr().prepare_session();
	return 0;
}

// coop.host(port) -> true | false, reason. Hosts the game that is loaded now.
int l_host(lua_State* L)
{
	u16 port = 0;
	if (!arg_port(L, 1, port))
		return fail2(L, "bad port (1..65535)");
	menu_cancel_pending(nullptr);
	std::string why;
	if (!menu_start_host(port, why))
		return fail2(L, why.c_str());
	lua_pushboolean(L, 1);
	return 1;
}

// coop.host_when_ready(port) -> true | false, reason. nil or 0 cancels a pending request.
int l_host_when_ready(lua_State* L)
{
	if (lua_isnoneornil(L, 1) || (lua_type(L, 1) == LUA_TNUMBER && lua_tonumber(L, 1) == 0))
	{
		menu_cancel_pending("cancelled from the menu");
		lua_pushboolean(L, 1);
		return 1;
	}
	u16 port = 0;
	if (!arg_port(L, 1, port))
		return fail2(L, "bad port (1..65535)");
	if (mgr().active())
		return fail2(L, "already in a co-op session");
	menu_clear_error();
	g_menu.pending = true;
	g_menu.pending_port = port;
	g_menu.pending_gen = join::world_generation();
	g_menu.pending_ms = mgr().now_ms();
	g_menu.ready_since = 0;
	pump_sync();
	::Msg("[coop] will host on port %u as soon as a game is loaded", u32(port));
	lua_pushboolean(L, 1);
	return 1;
}

// coop.connect("ip[:port]") -> true | false, reason. The result arrives later (session_info().phase).
int l_connect(lua_State* L)
{
	if (lua_type(L, 1) != LUA_TSTRING)
		return fail2(L, "address must be a string");
	size_t len = 0;
	const char* s = lua_tolstring(L, 1, &len);
	if (len == 0 || len > 255)
		return fail2(L, "bad address");
	xr_string address;
	u16 port = 0;
	if (!parse_endpoint(s, address, port))
		return fail2(L, "bad address (ip or ip:port)");
	if (mgr().active())
		return fail2(L, "already in a co-op session");
	menu_cancel_pending(nullptr);
	menu_clear_error();
	if (!mgr().start_client(address.c_str(), port))
	{
		std::string why = "could not start connecting to ";
		why += address.c_str();
		why += ", see the log";
		menu_error("start", why, false);
		return fail2(L, why.c_str());
	}
	note_start(address.c_str(), port);
	lua_pushboolean(L, 1);
	return 1;
}

// coop.disconnect() -> true if a session was running. Also drops a pending "host after loading".
int l_disconnect(lua_State* L)
{
	menu_cancel_pending("cancelled from the menu");
	const bool was = mgr().active();
	if (was)
	{
		note_user_stop();
		mgr().stop("left the session");
	}
	lua_pushboolean(L, was ? 1 : 0);
	return 1;
}

// --- glue for the menu and HUD scripts ---------------------------------------------------------

// coop.spot_is_local(type) -> bool
int l_spot_is_local(lua_State* L)
{
	if (lua_type(L, 1) != LUA_TSTRING)
	{
		lua_pushboolean(L, 0);
		return 1;
	}
	lua_pushboolean(L, story::spot_is_local(lua_tostring(L, 1)) ? 1 : 0);
	return 1;
}

// coop.story_hold_infos(on) -> bool (false: not a client in the world, nothing is held)
int l_story_hold_infos(lua_State* L)
{
	const int t = lua_type(L, 1);
	if (t != LUA_TBOOLEAN && t != LUA_TNIL)
	{
		lua_pushboolean(L, 0);
		return 1;
	}
	lua_pushboolean(L, story::hold_infos(lua_toboolean(L, 1) != 0) ? 1 : 0);
	return 1;
}

// coop.story_local_task(id[, on = true]) -> bool
int l_story_local_task(lua_State* L)
{
	const int t = lua_type(L, 2);
	if (lua_type(L, 1) != LUA_TSTRING || (t != LUA_TBOOLEAN && t != LUA_TNIL && t != LUA_TNONE))
	{
		lua_pushboolean(L, 0);
		return 1;
	}
	const bool on = t == LUA_TBOOLEAN ? lua_toboolean(L, 2) != 0 : true;
	lua_pushboolean(L, story::set_local_task(lua_tostring(L, 1), on) ? 1 : 0);
	return 1;
}

// Reads a Lua array of character ids (u16, not 0xffff) at `idx`: false if it has another key, a non-integer element or more
// than task_audience::kMaxMembers elements.
bool arg_characters(lua_State* L, int idx, u16 (&out)[task_audience::kMaxMembers], u32& n)
{
	n = 0;
	const size_t len = lua_objlen(L, idx);
	if (len > task_audience::kMaxMembers)
		return false;
	size_t keys = 0;
	lua_pushnil(L);
	while (lua_next(L, idx) != 0)
	{
		lua_pop(L, 1); // the value; the key stays for lua_next
		if (++keys > len)
		{
			lua_pop(L, 1); // the key: the traversal ends here
			return false; // a key that is no index 1..len
		}
	}
	for (size_t i = 1; i <= len; ++i)
	{
		lua_rawgeti(L, idx, int(i));
		const bool number = lua_type(L, -1) == LUA_TNUMBER;
		const lua_Number v = number ? lua_tonumber(L, -1) : -1;
		lua_pop(L, 1);
		if (!number || !(v >= 0 && v < lua_Number(task_audience::kNoCharacter)) || v != lua_Number(u16(v))) // NaN: out
			return false;
		out[n++] = u16(v);
	}
	return true;
}

// coop.story_task_audience(id, { character, ... } | nil) -> bool. Host: task `id` goes only to the players whose character
// (coop.avatar_of; 0 = the host's) is listed, and to every map server; {} = nobody but the map servers; nil = everybody again.
// False and no change on a client or a map server, or for a malformed call (not a string id, an id longer than the engine's
// task id limit, an element that is no character id, more than 64 of them).
int l_story_task_audience(lua_State* L)
{
	bool ok = false;
	const int t = lua_type(L, 2);
	if (decides_world() && lua_type(L, 1) == LUA_TSTRING)
	{
		size_t len = 0;
		const char* id = lua_tolstring(L, 1, &len);
		if (id && len == xr_strlen(id) && task_audience::id_ok(std::string_view(id, len))) // no NUL inside
		{
			if (t == LUA_TNIL || t == LUA_TNONE)
				ok = story::clear_task_audience(id);
			else if (t == LUA_TTABLE)
			{
				u16 members[task_audience::kMaxMembers];
				u32 n = 0;
				ok = arg_characters(L, 2, members, n) && story::set_task_audience(id, members, n);
			}
		}
	}
	lua_pushboolean(L, ok ? 1 : 0);
	return 1;
}

// coop.story_resend_tasks(peer) -> bool. Host: pending task changes go out, then joined player `peer` gets the full task list
// as he may see it now (a task he lost is removed there, one he gained is added). False for peer 0, a map server, a peer that
// is not joined, or off the host.
int l_story_resend_tasks(lua_State* L)
{
	lua_Number v = 0;
	const bool ok = decides_world() && arg_id(L, 1, v) && v == lua_Number(u32(v)) && story::resend_tasks(u32(v));
	lua_pushboolean(L, ok ? 1 : 0);
	return 1;
}

bool arg_local_id(lua_State* L, int idx, u16& out)
{
	lua_Number v = 0;
	if (!mgr().active() || !arg_id(L, idx, v) || v >= lua_Number(0xffff))
		return false;
	out = u16(v);
	return true;
}

// coop.life_of(local_id) -> "alive" | "wounded" | "dead" | "spectating" | "respawning" (0 = me), nil without a session
int l_life_of(lua_State* L)
{
	u16 id = 0;
	if (!arg_local_id(L, 1, id))
	{
		lua_pushnil(L);
		return 1;
	}
	lua_pushstring(L, survival::life_name(survival::life_of(id)));
	return 1;
}

// coop.out_of_run(character) -> host: the world says this character (0 = the host's) is out of a hardcore run
int l_out_of_run(lua_State* L)
{
	u16 id = 0;
	lua_pushboolean(L, decides_world() && arg_local_id(L, 1, id) && survival::out_of_run(id));
	return 1;
}

// coop.rollback_failed(character, seq): the host found no save to go back to, that death goes the checkpoint way
int l_rollback_failed(lua_State* L)
{
	u16 id = 0;
	u16 seq = 0;
	if (arg_local_id(L, 1, id) && arg_local_id(L, 2, seq))
		survival::rollback_failed(id, seq);
	return 0;
}

// coop.rollback_pending() -> true while the group waits for the host's load
int l_rollback_pending(lua_State* L)
{
	lua_pushboolean(L, survival::rollback_pending() ? 1 : 0);
	return 1;
}

// coop.saves_open() -> true in a session of the rollback death mode: saves work as in the single player game
int l_saves_open(lua_State* L)
{
	lua_pushboolean(L, survival::saves_open() ? 1 : 0);
	return 1;
}

// coop.bleed_left(local_id) -> milliseconds of bleed-out left (0 unless wounded), nil without a session
int l_bleed_left(lua_State* L)
{
	u16 id = 0;
	if (!arg_local_id(L, 1, id))
	{
		lua_pushnil(L);
		return 1;
	}
	lua_pushnumber(L, lua_Number(survival::bleed_left_ms(id)));
	return 1;
}

int l_player_interaction_select(lua_State* L)
{
	u32 ticket = 0;
	const char* action = lua_type(L, 2) == LUA_TSTRING ? lua_tostring(L, 2) : nullptr;
	lua_pushboolean(L, lua_api::arg_whole_u32(L, 1, 0xffffffffu, ticket) && survival::select_interaction(ticket, action));
	return 1;
}

int l_player_interaction_close(lua_State* L)
{
	u32 ticket = 0;
	if (lua_api::arg_whole_u32(L, 1, 0xffffffffu, ticket))
		survival::close_interaction(ticket);
	return 0;
}

int l_player_interaction_peer(lua_State* L)
{
	u32 ticket = 0;
	const PeerId peer = lua_api::arg_whole_u32(L, 1, 0xffffffffu, ticket)
	    ? survival::interaction_peer(ticket) : kInvalidPeer;
	if (peer == kInvalidPeer)
		lua_pushnil(L);
	else
		lua_pushnumber(L, peer);
	return 1;
}

int l_player_interaction_trade(lua_State* L)
{
	u32 ticket = 0;
	lua_pushboolean(L, lua_api::arg_whole_u32(L, 1, 0xffffffffu, ticket) &&
	    survival::request_player_trade(ticket));
	return 1;
}

int l_player_invitation_answer(lua_State* L)
{
	u32 id = 0;
	lua_pushboolean(L, lua_type(L, 2) == LUA_TBOOLEAN && lua_api::arg_whole_u32(L, 1, 0xffffffffu, id) &&
	    trade::answer_invitation(id, lua_toboolean(L, 2) != 0));
	return 1;
}

// coop.revive_progress() (docs/HUD_V2.md, scripts\coop_hud_revive.script) -> nil | table; nil without a session
// or when I neither hold USE on a wounded teammate nor lie wounded myself. A table has only the parts that apply:
//   reviving   = { peer, avatar_id, nick, progress 0..1, ms_left, item = "medkit"|"stimpack", section, sent }  I revive
//                somebody (sent: the hold is over, the Request is out, up to 3 s until coop_revive_done)
//   revived_by = { peer, avatar_id, nick, progress 0..1, ms_left }   a teammate holds USE on me (I am wounded)
//   give_up    = { progress 0..1, ms_left }                          I hold USE to bleed out at once (I am wounded)
//   bleed      = { left_ms, total_ms }                               I am wounded
// peer / avatar_id are left out when unknown (avatar_id in this machine's numbering). Calling it tells the engine a Lua HUD
// draws the down / revive state, so the engine's own text for it is not shown.
int l_revive_progress(lua_State* L)
{
	survival::ReviveProgress p;
	if (!mgr().active() || !survival::revive_progress(p))
	{
		lua_pushnil(L);
		return 1;
	}
	lua_newtable(L);
	if (p.reviving)
	{
		lua_newtable(L);
		if (p.target_peer != kInvalidPeer)
			lua_api::set_num(L, "peer", lua_Number(p.target_peer));
		if (p.target_local != coop::kNoId)
			lua_api::set_num(L, "avatar_id", lua_Number(p.target_local));
		lua_api::set_str(L, "nick", p.target_nick.c_str());
		lua_api::set_num(L, "progress", lua_Number(p.reviving_fraction));
		lua_api::set_num(L, "ms_left", lua_Number(p.reviving_left_ms));
		lua_api::set_str(L, "item", p.item_kind);
		lua_api::set_str(L, "section", p.item_section.c_str());
		lua_pushboolean(L, p.reviving_sent ? 1 : 0);
		lua_setfield(L, -2, "sent");
		lua_setfield(L, -2, "reviving");
	}
	if (p.revived_by)
	{
		lua_newtable(L);
		if (p.by_peer != kInvalidPeer)
			lua_api::set_num(L, "peer", lua_Number(p.by_peer));
		if (p.by_local != coop::kNoId)
			lua_api::set_num(L, "avatar_id", lua_Number(p.by_local));
		lua_api::set_str(L, "nick", p.by_nick.c_str());
		lua_api::set_num(L, "progress", lua_Number(p.by_fraction));
		lua_api::set_num(L, "ms_left", lua_Number(p.by_left_ms));
		lua_setfield(L, -2, "revived_by");
	}
	if (p.giving_up)
	{
		lua_newtable(L);
		lua_api::set_num(L, "progress", lua_Number(p.giveup_fraction));
		lua_api::set_num(L, "ms_left", lua_Number(p.giveup_left_ms));
		lua_setfield(L, -2, "give_up");
	}
	if (p.wounded)
	{
		lua_newtable(L);
		lua_api::set_num(L, "left_ms", lua_Number(p.bleed_left_ms));
		lua_api::set_num(L, "total_ms", lua_Number(p.bleed_total_ms));
		lua_setfield(L, -2, "bleed");
	}
	return 1;
}
} // namespace
} // namespace script

namespace script
{
namespace
{
// coop.player_safemode(peer) -> bool (weapon lowered), nil if unknown
int l_player_safemode(lua_State* L)
{
	lua_Number v = 0;
	if (!mgr().active() || !arg_id(L, 1, v))
	{
		lua_pushnil(L);
		return 1;
	}
	const PeerId peer = PeerId(v);
	if (peer == mgr().self())
	{
		CActor* a = g_pGameLevel ? smart_cast<CActor*>(Level().CurrentEntity()) : nullptr;
		if (!a)
			lua_pushnil(L);
		else
			lua_pushboolean(L, a->is_safemode() ? 1 : 0);
		return 1;
	}
	bool lowered = false;
	const u16 avatar = world::avatar_of(peer);
	if (avatar == coop::kNoId || !players::avatar_safemode(avatar, lowered))
		lua_pushnil(L);
	else
		lua_pushboolean(L, lowered ? 1 : 0);
	return 1;
}

// coop.avatar_headlamp(obj_id) -> true, dx, dy, dz while the head torch of that player's character is on here: the unit
// direction of its beam, as place_light (coop_equip.cpp) aims it. false when it is off, not known, or the character has
// no view yet. scripts\coop_hud_glare
int l_avatar_headlamp(lua_State* L)
{
	u16 id = 0;
	float yaw = 0.f, pitch = 0.f;
	if (!arg_local_id(L, 1, id) || !players::avatar_headlamp(id) || !players::avatar_view(id, yaw, pitch))
	{
		lua_pushboolean(L, 0);
		return 1;
	}
	Fvector dir;
	dir.setHP(yaw, -pitch);
	lua_pushboolean(L, 1);
	lua_pushnumber(L, lua_Number(dir.x));
	lua_pushnumber(L, lua_Number(dir.y));
	lua_pushnumber(L, lua_Number(dir.z));
	return 4;
}

// coop.talk_holder(npc_id) -> peer id of the player talking to that NPC (host only; 0 = the host
// himself), nil if nobody, on a client or without a session.
int l_talk_holder(lua_State* L)
{
	lua_Number v = 0;
	if (!net::host() || !arg_id(L, 1, v) || v >= lua_Number(0xffff))
	{
		lua_pushnil(L);
		return 1;
	}
	const PeerId holder = dialog::host_talk_holder(u16(v));
	if (holder == kInvalidPeer)
		lua_pushnil(L);
	else
		lua_pushnumber(L, lua_Number(holder));
	return 1;
}

// coop.talk_recent(peer, npc_id, ms) -> true if player `peer` holds the talk lock of
// NPC npc_id (host numbering) now or held it no more than ms ago (ms within 0..60000); false otherwise, on a client and
// on bad arguments. coop_npc_companions takes a client's recruit only right after a talk.
int l_talk_recent(lua_State* L)
{
	lua_Number peer = 0, npc = 0, ms = 0;
	const bool ok = net::host() && arg_id(L, 1, peer) && arg_id(L, 2, npc) && npc < lua_Number(0xffff) &&
	    lua_type(L, 3) == LUA_TNUMBER;
	if (ok)
		ms = lua_tonumber(L, 3);
	lua_pushboolean(L, ok && ms >= 0 && ms <= 60000 &&
	    dialog::host_talked_recently(PeerId(peer), u16(npc), u32(ms)) ? 1 : 0);
	return 1;
}

// coop.protocol() -> the version of the wire protocol this exe speaks (the context line of the log, scripts\coop_main.script).
int l_protocol(lua_State* L)
{
	lua_pushnumber(L, lua_Number(kProtocolVersion));
	return 1;
}

// The engine keeps the functions bound by scripts for the life of the process. The script thread owns the table.
lua_hooks::Table g_hooks;

// coop.bind_hook(point, "module.fn") -> true | false, why: the script that answers one of the engine's points binds its function
// there (xrCoop/coop_lua_hooks.h, the list of the points and what each asks). A script binds at its on_game_start on every
// machine; the same binding again is accepted, another function for a bound point is refused.
int l_bind_hook(lua_State* L)
{
	if (lua_type(L, 1) != LUA_TSTRING)
	{
		lua_pushboolean(L, 0);
		lua_pushliteral(L, "point must be a string");
		return 2;
	}
	lua_hooks::Bound b = lua_hooks::Bound::BadPath;
	if (lua_type(L, 2) == LUA_TSTRING)
	{
		size_t point_len = 0, path_len = 0;
		const char* point = lua_tolstring(L, 1, &point_len);
		const char* path = lua_tolstring(L, 2, &path_len);
		b = g_hooks.bind(std::string_view(point, point_len), std::string_view(path, path_len));
	}
	if (lua_hooks::bound_ok(b))
	{
		lua_pushboolean(L, 1);
		return 1;
	}
	lua_pushboolean(L, 0);
	lua_pushstring(L, lua_hooks::bound_text(b));
	return 2;
}

// A peer id from argument `idx`: a whole number 0 .. kInvalidPeer - 1.
bool arg_peer_id(lua_State* L, int idx, PeerId& out)
{
	uint32_t v = 0;
	if (!lua_api::arg_whole_u32(L, idx, double(kInvalidPeer - 1), v))
		return false;
	out = PeerId(v);
	return true;
}

// coop.is_player_peer(from) -> bool: `from` is a player's slot (0 the host's seat, 1 .. kMaxPlayers the clients), not a map
// server's link. Anything but a peer id: false.
int l_is_player_peer(lua_State* L)
{
	PeerId peer = kInvalidPeer;
	lua_pushboolean(L, arg_peer_id(L, 1, peer) && peer < kMaxPeerSlots ? 1 : 0);
	return 1;
}

// coop.is_map_link(from) -> bool: `from` is no player's slot, so the link of a map server (the only connections whose ids lie past
// the player slots; a map server's id is no slot by the protocol). Anything but a peer id: false.
int l_is_map_link(lua_State* L)
{
	PeerId peer = kInvalidPeer;
	lua_pushboolean(L, arg_peer_id(L, 1, peer) && peer >= kMaxPeerSlots ? 1 : 0);
	return 1;
}

// coop.join_generation(peer) -> the world decider's live join serial, or 0 if there is no live join.
int l_join_generation(lua_State* L)
{
	PeerId peer;
	lua_pushnumber(L, lua_Number(arg_peer_id(L, 1, peer) ? join::join_generation(peer) : 0));
	return 1;
}

int l_plugin_players(lua_State* L)
{
    lua_newtable(L);

    const auto& session = mgr().session();
    if (!dedicated::on() || !net::host() || !session.is_active())
        return 1;

    int index = 0;
    session.for_each_joined([L, &index](const PeerInfo& player)
    {
        if (player.id == kHostPeer || player.id >= kMaxPeerSlots ||
            player.state != PeerState::Joined)
            return;

        const u64 generation = join::join_generation(player.id);

        lua_newtable(L);
        lua_api::set_num(L, "session_slot", static_cast<lua_Number>(player.id));
        lua_api::set_str(L, "nick", player.nick);
        if (player.connection_id != 0)
            lua_api::set_str(L, "connection_id", std::to_string(player.connection_id));
        lua_api::set_bool(L, "ready", generation != 0);
        lua_api::set_num(L, "join_generation", static_cast<lua_Number>(generation));

        if (generation != 0)
        {
            const levels::LevelId level = levels::level_of_player(player.id);
            if (level != levels::wire::kNoLevel)
            {
                lua_api::set_num(L, "level_id", static_cast<lua_Number>(level));
                if (const char* name = levels::level_name(level))
                    lua_api::set_str(L, "level_name", name);
            }
        }

        lua_rawseti(L, -2, ++index);
    });

    return 1;
}

const char* plugin_map_state(levels::ServerState state)
{
    switch (state)
    {
    case levels::ServerState::Off:      return "off";
    case levels::ServerState::Starting: return "starting";
    case levels::ServerState::Ready:    return "ready";
    case levels::ServerState::Serving:  return "serving";
    case levels::ServerState::Draining: return "draining";
    case levels::ServerState::Stopping: return "stopping";
    case levels::ServerState::Lost:     return "lost";
    }
    return "unknown";
}

int l_plugin_maps(lua_State* L)
{
    lua_newtable(L);

    if (!dedicated::on() || !net::host() || !mgr().session().is_active())
        return 1;

    int index = 0;
    for (const levels::MapSlot& slot : mapserver::host_slots())
    {
        lua_newtable(L);
        lua_api::set_num(L, "level_id", static_cast<lua_Number>(slot.level));
        if (const char* name = levels::level_name(slot.level))
            lua_api::set_str(L, "level_name", name);

        lua_api::set_str(L, "state", plugin_map_state(mapserver::host_life_of(slot.level)));
        lua_api::set_bool(L, "ready", mapserver::host_ready(slot.level));
        lua_api::set_num(L, "assigned_players",
            static_cast<lua_Number>(levels::host_map_players(slot.level)));
		levels::wire::MapServerStateMsg metrics;
		if (mapserver::host_metrics(slot.level, metrics))
		{
			lua_api::set_num(L, "frame_interval_avg_ms", metrics.frame_avg_ms);
			lua_api::set_num(L, "frame_interval_max_ms", metrics.frame_max_ms);
			lua_api::set_num(L, "online_objects", metrics.online);
			lua_api::set_num(L, "private_memory_mb", metrics.mem_mb);
		}

        lua_rawseti(L, -2, ++index);
    }

    return 1;
}

int plugin_chat_tell(lua_State* L, bool by_connection)
{
    const auto fail = [L](const char* reason)
    {
        lua_pushboolean(L, 0);
        lua_pushstring(L, reason);
        return 2;
    };

    auto& session = mgr().session();
    if (!dedicated::on() || !net::host() || !session.is_active())
        return fail("server_inactive");

    PeerId peer = kInvalidPeer;
    if (!arg_peer_id(L, 1, peer) || peer == kHostPeer || peer >= kMaxPeerSlots)
        return fail("invalid_player");

    const PeerInfo* player = session.peer(peer);
    if (!player || player->state != PeerState::Joined)
        return fail("player_not_connected");

    if (by_connection)
    {
        size_t size = 0;
        const char* id = lua_type(L, 2) == LUA_TSTRING ? lua_tolstring(L, 2, &size) : nullptr;
        if (!id || size == 0 || size > 20 || !std::all_of(id, id + size, [](char ch) { return ch >= '0' && ch <= '9'; }))
            return fail("invalid_connection");
        if (player->connection_id == 0 || std::to_string(player->connection_id).compare(0, std::string::npos, id, size) != 0)
            return fail("stale_connection");
    }
    else
    {
        if (lua_type(L, 2) != LUA_TNUMBER)
            return fail("invalid_generation");
        const u64 generation = join::join_generation(peer);
        if (generation == 0)
            return fail("player_not_ready");
        if (lua_tonumber(L, 2) != static_cast<lua_Number>(generation))
            return fail("stale_player");
    }

    size_t size = 0;
    const char* text = lua_type(L, 3) == LUA_TSTRING
        ? lua_tolstring(L, 3, &size)
        : nullptr;

    if (!text || size == 0)
        return fail("invalid_text");
    if (size > 512)
        return fail("text_too_long");
    if (std::memchr(text, '\0', size))
        return fail("invalid_text");

    if (by_connection)
    {
        if (!session.send_connection_chat(peer, player->connection_id, text))
            return fail("send_failed");
    }
    else
    {
        Writer payload;
        payload.u32(kHostPeer);
        payload.str(text);
        session.send(peer, Lane::Reliable, Msg::Chat, payload);
    }

    lua_pushboolean(L, 1);
    return 1;
}

int l_plugin_chat_tell(lua_State* L) { return plugin_chat_tell(L, false); }
int l_plugin_chat_tell_connection(lua_State* L) { return plugin_chat_tell(L, true); }

const PeerInfo* plugin_connection_arg(lua_State* L, int slot_index, int id_index)
{
	PeerId slot = kInvalidPeer;
	if (!arg_peer_id(L, slot_index, slot) || slot == kHostPeer || slot >= kMaxPeerSlots || lua_type(L, id_index) != LUA_TSTRING)
		return nullptr;
	const PeerInfo* peer = mgr().session().peer(slot);
	size_t size = 0;
	const char* id = lua_tolstring(L, id_index, &size);
	return peer && peer->state == PeerState::Joined && peer->connection_id != 0 &&
	    std::to_string(peer->connection_id).compare(0, std::string::npos, id, size) == 0 ? peer : nullptr;
}

int l_plugin_is_operator(lua_State* L)
{
	const PeerInfo* peer = plugin_server_active() ? plugin_connection_arg(L, 1, 2) : nullptr;
	lua_pushboolean(L, peer && peer->host_rights);
	return 1;
}

int l_plugin_kick(lua_State* L)
{
	const auto fail = [L](const char* reason) { lua_pushboolean(L, 0); lua_pushstring(L, reason); return 2; };
	if (!plugin_server_active()) return fail("server_inactive");
	const PeerInfo* actor = plugin_connection_arg(L, 1, 2);
	if (!actor || !actor->host_rights) return fail("not_operator");
	const PeerInfo* target = plugin_connection_arg(L, 3, 4);
	if (!target) return fail("stale_connection");
	if (target->host_rights) return fail("protected_player");
	size_t size = 0;
	const char* reason = lua_type(L, 5) == LUA_TSTRING ? lua_tolstring(L, 5, &size) : nullptr;
	if (!reason || size == 0 || size > 256 || std::memchr(reason, '\0', size)) return fail("invalid_reason");
	mgr().session().kick(target->id, RejectReason::Kicked, std::string(reason, size));
	lua_pushboolean(L, 1);
	return 1;
}

int l_plugin_request_save(lua_State* L)
{
	const u32 id = plugin_server_active() ? autosave::request_plugin_save() : 0;
	if (id == 0)
	{
		lua_pushnil(L);
		lua_pushstring(L, plugin_server_active() ? "save_busy" : "server_inactive");
		return 2;
	}
	lua_pushnumber(L, id);
	return 1;
}

int l_plugin_timer_enable(lua_State* L)
{
	g_plugin_timer_tick = plugin_server_active() && lua_toboolean(L, 1) != 0;
	return 0;
}

int l_plugin_clock_us(lua_State* L)
{
	using namespace std::chrono;
	static const auto start = steady_clock::now();
	lua_pushnumber(L, static_cast<lua_Number>(duration_cast<microseconds>(steady_clock::now() - start).count()));
	return 1;
}

int l_plugin_server_status(lua_State* L)
{
	lua_newtable(L);
	const auto& session = mgr().session();
	const bool active = dedicated::on() && net::host() && session.is_active();
	lua_api::set_bool(L, "active", active);
	if (!active)
		return 1;

	u32 connected = 0;
	u32 ready = 0;
	session.for_each_joined([&](const PeerInfo& player)
	{
		if (player.id == kHostPeer || player.id >= kMaxPeerSlots || player.state != PeerState::Joined)
			return;
		++connected;
		if (join::join_generation(player.id) != 0)
			++ready;
	});
	lua_api::set_num(L, "connected_players", connected);
	lua_api::set_num(L, "ready_players", ready);
	lua_api::set_num(L, "max_players", session.max_players());
	lua_api::set_num(L, "running_maps", mapserver::host_running());
	lua_api::set_num(L, "session_serial", static_cast<lua_Number>(join::host_session_serial()));
	lua_api::set_num(L, "world_epoch", join::host_world_epoch());
	return 1;
}

int l_plugin_grant_money(lua_State* L)
{
	const auto fail = [L](const char* reason)
	{
		lua_pushnil(L);
		lua_pushstring(L, reason);
		return 2;
	};
	if (!dedicated::on() || !net::host() || !mgr().session().is_active())
		return fail("server_inactive");

	PeerId peer = kInvalidPeer;
	u32 amount = 0;
	size_t key_size = 0;
	const char* key_text = lua_type(L, 4) == LUA_TSTRING ? lua_tolstring(L, 4, &key_size) : nullptr;
	if (!arg_peer_id(L, 1, peer) || peer == kHostPeer || peer >= kMaxPeerSlots || lua_type(L, 2) != LUA_TNUMBER ||
	    !lua_api::arg_whole_u32(L, 3, money::max_money(), amount) || amount == 0 || !key_text || key_size == 0 || key_size > 128)
		return fail("invalid_arguments");
	const lua_Number generation = lua_tonumber(L, 2);
	const std::string key(key_text, key_size);
	const u64 live_generation = join::join_generation(peer);
	if (live_generation == 0 || generation != static_cast<lua_Number>(live_generation))
		return fail("stale_player");
	const PeerInfo* player = mgr().session().peer(peer);
	std::string digest;
	if (!player || !key_digest_hex(player->key, digest))
		return fail("no_character");
	const auto found = g_plugin_rewards.find(key);
	if (found != g_plugin_rewards.end())
	{
		const PluginReward& reward = found->second;
		if (reward.player_digest != digest || reward.amount != amount)
			return fail("operation_conflict");
		lua_pushnumber(L, reward.added);
		return 1;
	}

	if (g_plugin_rewards.size() >= 4096)
		return fail("operation_limit");
	const u16 character = join::proxy_of_peer(peer);
	if (character == kNoId)
		return fail("no_character");
	const auto receipt = g_plugin_rewards.emplace(key, PluginReward{digest, amount, 0}).first;
	if (!money::host_add_to_character(character, amount, "plugin reward", receipt->second.added))
	{
		g_plugin_rewards.erase(receipt);
		return fail("no_character");
	}
	lua_pushnumber(L, receipt->second.added);
	return 1;
}

int l_plugin_reward_snapshot(lua_State* L)
{
	lua_newtable(L);
	if (!dedicated::on()) return 1;
	int index = 0;
	for (const auto& entry : g_plugin_rewards)
	{
		lua_newtable(L);
		lua_api::set_str(L, "operation_id", entry.first);
		lua_api::set_str(L, "player_digest", entry.second.player_digest);
		lua_api::set_num(L, "amount", entry.second.amount);
		lua_api::set_num(L, "added", entry.second.added);
		lua_rawseti(L, -2, ++index);
	}
	return 1;
}

int l_plugin_restore_rewards(lua_State* L)
{
	if (!dedicated::on()) return 0;
	std::map<std::string, PluginReward> restored;
	const size_t count = lua_istable(L, 1) ? lua_objlen(L, 1) : 0;
	if (count > 4096)
		return luaL_argerror(L, 1, "too many reward receipts");
	bool valid = true;
	for (size_t i = 1; valid && i <= count; ++i)
	{
		lua_rawgeti(L, 1, static_cast<int>(i));
		if (!lua_istable(L, -1)) { lua_pop(L, 1); valid = false; break; }
		lua_getfield(L, -1, "operation_id");
		lua_getfield(L, -2, "player_digest");
		lua_getfield(L, -3, "amount");
		lua_getfield(L, -4, "added");
		size_t key_size = 0, digest_size = 0;
		const char* key = lua_type(L, -4) == LUA_TSTRING ? lua_tolstring(L, -4, &key_size) : nullptr;
		const char* digest = lua_type(L, -3) == LUA_TSTRING ? lua_tolstring(L, -3, &digest_size) : nullptr;
		u32 amount = 0, added = 0;
		valid = key && key_size > 0 && key_size <= 128 && digest && digest_size == kKeyDigestHexDigits &&
		    lua_api::arg_whole_u32(L, -2, 0xffffffffu, amount) && amount > 0 && lua_api::arg_whole_u32(L, -1, amount, added);
		if (valid)
			valid = restored.emplace(std::string(key, key_size), PluginReward{std::string(digest, digest_size), amount, added}).second;
		lua_pop(L, 5);
	}
	if (valid)
		g_plugin_rewards.swap(restored);
	else
		::Msg("! [coop] invalid plugin reward receipts in save");
	lua_pushboolean(L, valid);
	return 1;
}

// coop.session_identity() -> host session-start serial and world generation.
int l_session_identity(lua_State* L)
{
	lua_pushnumber(L, lua_Number(join::host_session_serial()));
	lua_pushnumber(L, lua_Number(join::world_generation()));
	return 2;
}

// coop.mode_stamp() -> integer: the same number on two calls only if no answer of the mode facade can have changed between them
// (xrCoop/coop_mode_stamp.h; the places that bump it: Manager::frame). Exists in every process, in a session or not.
int l_mode_stamp(lua_State* L)
{
	lua_pushnumber(L, lua_Number(g_mode_stamp.now()));
	return 1;
}

void register_raw(lua_State* L)
{
	g_mode_stamp.bump(); // a new Lua state: a level starts or is loaded
	static const luaL_Reg fns[] = {
		{"players", &l_players},
		{"server_link", &l_server_link},
		{"has_host_rights", &l_has_host_rights},
		{"operator_command", &l_operator_command},
		{"members", &l_members},
		{"avatar_of", &l_avatar_of},
		{"join_generation", &l_join_generation},
        {"plugin_players", &l_plugin_players},
		{"session_identity", &l_session_identity},
		{"peer_of_avatar", &l_peer_of_avatar},
		{"is_player_peer", &l_is_player_peer},
		{"is_map_link", &l_is_map_link},
		{"mode_stamp", &l_mode_stamp},
		{"owners_known", &l_owners_known},
		{"to_host_id", &l_to_host_id},
		{"to_local_id", &l_to_local_id},
		{"send_event", &l_send_event},
		{"reserve_world_event", &l_reserve_world_event},
		{"my_level", &levels::lua_my_level},
        {"plugin_maps", &l_plugin_maps}, // the Core's scripts ask it without the server's table coop.levels
		{"send_chat", &l_send_chat},
		{"plugin_chat_broadcast", &l_plugin_chat_broadcast},
		{"plugin_register_command", &l_plugin_register_command},
		{"plugin_unregister_command", &l_plugin_unregister_command},
		{"plugin_server_status", &l_plugin_server_status},
		{"plugin_grant_money", &l_plugin_grant_money},
		{"plugin_is_operator", &l_plugin_is_operator},
		{"plugin_kick", &l_plugin_kick},
		{"plugin_request_save", &l_plugin_request_save},
		{"plugin_timer_enable", &l_plugin_timer_enable},
		{"plugin_clock_us", &l_plugin_clock_us},
		{"plugin_reward_snapshot", &l_plugin_reward_snapshot},
		{"plugin_restore_rewards", &l_plugin_restore_rewards},
        {"plugin_chat_tell", &l_plugin_chat_tell},
		{"plugin_chat_tell_connection", &l_plugin_chat_tell_connection},
        {"plugin_chat_history", &l_plugin_chat_history},
		{"stash_set", &l_stash_set},
		{"stash_get", &l_stash_get},
		{"world_epoch", &l_world_epoch},
		{"condition_carried", &l_condition_carried},
		{"event_tick", &l_event_tick}, // weapon riders bound to the instance (scripts\coop_mods_item_state)
		{"released_after", &l_released_after},
		{"release_serial", &l_release_serial},
		{"session_info", &l_session_info},
		{"prepare_session", &l_prepare_session},
		{"host", &l_host},
		{"host_when_ready", &l_host_when_ready},
		{"connect", &l_connect},
		{"disconnect", &l_disconnect},
		{"spot_is_local", &l_spot_is_local},
		{"story_hold_infos", &l_story_hold_infos},
		{"story_local_task", &l_story_local_task},
		{"quest_stash_bind", &requests::lua_bind_reserved_stash},
		{"quest_stash_drop", &requests::lua_drop_reserved_stash},
		{"story_task_audience", &l_story_task_audience}, // who sees a task
		{"story_resend_tasks", &l_story_resend_tasks},
		{"life_of", &l_life_of},
		{"out_of_run", &l_out_of_run},
		{"rollback_failed", &l_rollback_failed},
		{"rollback_pending", &l_rollback_pending},
		{"saves_open", &l_saves_open},
		{"bleed_left", &l_bleed_left},
		{"player_interaction_select", &l_player_interaction_select},
		{"player_interaction_close", &l_player_interaction_close},
		{"party_invite", &party::lua_invite},
		{"party_answer", &party::lua_answer},
		{"party_leave", &party::lua_leave},
		{"party_kick", &party::lua_kick},
		{"party_state", &party::lua_state},
		{"party_quest_characters", &party::lua_quest_characters},
		{"player_interaction_peer", &l_player_interaction_peer},
		{"player_interaction_trade", &l_player_interaction_trade},
		{"player_invitation_answer", &l_player_invitation_answer},
		{"revive_progress", &l_revive_progress}, // the revive / give-up holds for scripts\coop_hud_revive
		{"player_safemode", &l_player_safemode},
		{"avatar_headlamp", &l_avatar_headlamp}, // scripts\coop_hud_glare
		{"instrument", &players::lua_instrument},
		{"talk_holder", &l_talk_holder},
		{"talk_recent", &l_talk_recent},
		{"protocol", &l_protocol},
		{"bind_hook", &l_bind_hook}, // a script answers one of the engine's points (xrCoop/coop_lua_hooks.h)
		{"explode_as", &coop::requests::lua_explode_as}, // a planted charge goes off as its planter
		{"personal_section", &coop::requests::lua_personal_section}, // a map script's zones of this section are a client's own
		{"lease_ids", &coop::requests::lua_lease_ids}, // ids this client can create its own items with now
		{"lease_waiting", &coop::requests::lua_lease_waiting}, // an item that waits for the host
		{"writes", &coop::writing::lua_writes}, // this process writes the object (coop_mode.writes)
		{"search_window", &coop::trade::lua_search_window}, // what Anomaly's Lua inventory searches now (scripts\coop_mods_items)
		{"trade_deal", &coop::trade::lua_trade_deal}, // the deal of a copy's Lua trade window (scripts\coop_trade_window)
		{nullptr, nullptr},
	};
	if (!lua_api::fill(L, nullptr, fns))
	{
		::Msg("! [coop] script namespace 'coop' was not created, Lua API unavailable");
		return;
	}
	money::register_lua(L); // coop.money_give / money_grant / money_set / money_of / talk_lock_of
	router::register_lua(L); // coop.route.of / runs / note / none_functions (scripts\coop_route.script)
	syncapi::register_lua(L); // coop.sync.* (coop_sync_api.h)
	game::register_lua(L); // coop.game.* (coop_game_settings.h)
	join::register_lua(L); // transition wait: coop.transition() (coop_join.cpp, scripts\coop_hud_transition.script)
	levels::register_lua(L); // coop.levels.*, coop.is_world_server / is_player / is_mirror (coop_levels.cpp)
	register_layers_lua(L); // the layers' own tables: the server's srv.* (srv/coop_srv_script.cpp)
	debug::register_lua(L); // coop.debug.* (coop_debug.h)
	objects::register_lua(L); // coop.loop_path, coop.loop_path_rule (coop_objects.h)
	vehicles::register_lua(L); // coop.vehicle.status / exit (coop_vehicles.h)
	progress::register_lua(L); // coop.progress.* (coop_progress.h)
	items::register_lua(L); // coop.items.set_initial(id, t) (coop_initial_state.h)
	player_touch::register_lua(L); // coop.player_touch_zones({id, ...}) (scripts\coop_transition_route.script)
	checkpoints::register_lua(L); // coop.checkpoint.* (coop_checkpoints.h)
	rest::register_lua(L); // coop.rest.* (coop_rest.h)
	autosave::register_lua(L); // coop.autosave.* (coop_autosave.h): the Restore window, coop_saves.script
}
} // namespace

luafn::Fail detail::dispatch_hook(lua_hooks::Hook h, int (*push)(lua_State*, const void*), int nres,
    void (*read)(lua_State*, const void*), std::string& error, const void* ctx)
{
	return luafn::call_hook(ai().script_engine().lua(), g_hooks, h, nullptr,
	    [push, ctx](lua_State* L) { return push(L, ctx); }, nres,
	    [read, ctx](lua_State* L) { read(L, ctx); }, error);
}

// ScriptEvent goes both ways (Either): each side has its own function, so that the host player's copy on the
// internal channel never runs the world server's part.
void install_server(Session& s)
{
	// Hosting again in the same Lua state does not run axr_main's on_game_start a second time.
	if (g_ai_space)
		call_module("coop_world_events", "on_game_start", [](lua_State*) { return 0; });
	s.on(Msg::ScriptEvent, &server_on_script_event);
}

void install_client(Endpoint& e) { e.on(Msg::ScriptEvent, &client_on_script_event); }

void note_peer_left(PeerId id)
{
	if (id != kHostPeer && id < kMaxPeerSlots)
		g_stats.peer_left_at[id] = mgr().now_ms();
}

void note_peer_joined(PeerId id)
{
	if (id != kHostPeer && id < kMaxPeerSlots)
		g_stats.peer_left_at[id].reset();
}

void reset()
{
	g_outbox.clear();
	g_inbox.clear();
	g_inbox_bytes = 0;
	g_lost_events = 0;
	g_chat.clear();
	g_engine.clear();
	g_stats = Stats();
	g_pacer.reset();
	std::lock_guard<std::mutex> lock(g_release_lock);
	g_releases.clear_kept();
}

void note_released(u16 id)
{
	if (!mgr().active())
		return; // single player: no rider waits, nothing asks
	const u64 tick = ++g_tick;
	std::lock_guard<std::mutex> lock(g_release_lock);
	g_releases.note(id, tick);
	++g_release_serial; // also for a kept instance's release, which changes no answer: n only has to move when one changes
}

void keep_instance(u16 id)
{
	if (!mgr().active())
		return;
	std::lock_guard<std::mutex> lock(g_release_lock);
	g_releases.keep_next(id);
}

void unkeep_instance(u16 id)
{
	if (!mgr().active())
		return;
	std::lock_guard<std::mutex> lock(g_release_lock);
	g_releases.unkeep(id);
}

void frame()
{
	PROF_EVENT("coop/coop_script/frame");
	if (!mgr().active())
	{
		if (!g_outbox.empty() || !g_inbox.empty() || !g_chat.empty() || !g_engine.empty())
			reset();
		return;
	}
	flush_outbox();
	if (!lua_ready())
	{
		g_lua_back_ms = mgr().now_ms();
		return;
	}
	deliver_chat();
	deliver_inbox();
	deliver_engine();
	deliver_lost();
	if (g_plugin_timer_tick && plugin_server_active())
		call_module("coop_srv_plugins", "on_timer_frame", [](lua_State*) { return 0; });
}

void on_actor_revived(uint32_t reviver_peer, const char* medkit_section)
{
	queue_callback("coop_actor_revived", {reviver_peer == kInvalidPeer ? cb_nil() : cb_int(reviver_peer),
	                                         medkit_section && *medkit_section ? cb_str(medkit_section) : cb_nil()});
}

void on_container_opened(uint32_t peer, u16 container_id) { queue_callback("coop_on_container_opened", {cb_int(peer), cb_int(container_id)}); }

CallbackArg cb_nil() { return CallbackArg(); }

CallbackArg cb_bool(bool v)
{
	CallbackArg a;
	a.kind = CallbackArg::Bool;
	a.i = v ? 1 : 0;
	return a;
}

CallbackArg cb_int(s64 v)
{
	CallbackArg a;
	a.kind = CallbackArg::Int;
	a.i = v;
	return a;
}

CallbackArg cb_str(const char* v)
{
	CallbackArg a;
	if (!v)
		return a;
	a.kind = CallbackArg::Str;
	a.s = v;
	return a;
}

void queue_callback(const char* name, std::initializer_list<CallbackArg> args)
{
	size_t n = 0; // bounded: a name past kMaxName is refused anyway
	if (name)
		while (n <= kMaxName && name[n])
			++n;
	bool ok = WorldEventReservations::valid_name(name, n) && args.size() <= kMaxCallbackArgs;
	for (const CallbackArg& a : args)
		if (a.kind == CallbackArg::Str && a.s.size() > kMaxCallbackStr)
			ok = false;
	if (!ok)
	{
		++g_stats.engine_invalid;
		if (lua_errors::line_allowed(g_stats.engine_invalid, kLogBurst))
			::Msg("! [coop] engine callback '%.64s' dropped: bad name, %u arguments (max %u) or a string over %u bytes",
			    name ? name : "(null)", u32(args.size()), u32(kMaxCallbackArgs), u32(kMaxCallbackStr));
		return;
	}
	EngineEvent e;
	e.name.assign(name, n);
	e.args.assign(args.begin(), args.end());
	push_engine_event(std::move(e));
}

void on_chat(const char* nick, const char* text, uint32_t from)
{
	if (!text || !*text)
		return;
	if (g_chat.size() >= kMaxChat)
	{
		g_chat.pop_front();
		++g_stats.drop_overflow;
	}
	ChatLine c;
	c.nick = nick ? nick : "?";
	c.text = text;
	c.from = from;
	c.t_ms = mgr().now_ms();
    if (dedicated::on() && net::host() && mgr().session().is_active())
        {
            g_plugin_chat_history.push_back(c);
            if (g_plugin_chat_history.size() > kPluginChatHistoryCapacity)
                g_plugin_chat_history.pop_front();
        }
	g_chat.push_back(std::move(c));
}

void clear_plugin_chat_history()
{
    g_plugin_chat_history.clear();
}

u32 plugin_command_token(const std::string& name, bool& operator_only)
{
	const auto it = g_plugin_commands.find(name);
	if (it == g_plugin_commands.end())
		return 0;
	operator_only = it->second.operator_only;
	return it->second.token;
}

void clear_plugin_commands()
{
	g_plugin_commands.clear();
	g_plugin_timer_tick = false;
}

void clear_plugin_rewards()
{
	g_plugin_rewards.clear();
}

void plugin_save_result(const char* reason, const char* slot, const char* error, bool immediate, u32 request_id)
{
	if (!dedicated::on() || !net::host() || !mgr().session().is_active())
		return;
	const char* callback = error ? "coop_plugin_world_save_failed" : "coop_plugin_world_saved";
	const char* detail = error ? error : slot;
	if (!immediate)
	{
		queue_callback(callback, {cb_str(reason), cb_str(detail), request_id ? cb_int(request_id) : cb_nil()});
		return;
	}
	if (lua_ready())
		send_script_callback(callback, [reason, detail, request_id](lua_State* L)
		{
			lua_pushstring(L, reason);
			lua_pushstring(L, detail);
			if (request_id) lua_pushnumber(L, request_id); else lua_pushnil(L);
			return 3;
		});
}

void on_rejected(RejectReason reason, const char* text, const ManifestDiff& diff)
{
	++g_ui.rejections;
	g_reject = Rejection();
	g_reject.pending = true;
	g_reject.reason = reason;
	g_reject.text = text ? text : "";
	copy_capped(diff.missing_here, g_reject.missing, g_reject.missing_total);
	copy_capped(diff.extra_here, g_reject.extra, g_reject.extra_total);
	copy_capped(diff.differ, g_reject.differ, g_reject.differ_total);
	g_reject.t_ms = mgr().now_ms();
	pump_sync();
	// co-op menu: the refusal is the last error until the next attempt
	std::string why = text && *text ? text : reject_reason_name(reason);
	menu_error(reject_reason_name(reason), why, false);
	g_menu.rejected_ms = g_menu.last_ms;
}

void note_start(const char* address, u16 port)
{
	g_menu.port = port;
	g_menu.address = address ? address : "";
	g_menu.user_stop = false;
	g_end = EndNotice(); // a new session: the last one is not news any more
	if (!address)
		menu_cancel_pending(nullptr);
}

void note_start_failed(const char* why) { menu_error("start", why ? why : "could not start the session", false); }

void note_user_stop() { g_menu.user_stop = true; }

void on_session_end(const char* reason, const char* code)
{
	g_world_events.clear();
	const bool by_user = g_menu.user_stop;
	g_menu.user_stop = false;
	g_menu.port = 0;
	g_menu.address.clear();
	// A refusal (on_rejected) is followed by the transport closing: keep the precise one.
	if (!by_user && g_menu.rejected_ms && mgr().now_ms() - g_menu.rejected_ms < kRejectShadowMs)
		return;
	menu_error(by_user ? "left" : code ? code : "failed", reason && *reason ? reason : "the session ended", by_user);
	if (!by_user && net::client() && g_pGameLevel) // the same test as join::on_session_lost, which leaves the world
	{
		g_end.pending = true;
		g_end.code = g_menu.last_code;
		g_end.text = g_menu.last_error;
		pump_sync();
	}
}

void parity_command(const char* tag)
{
	if (!lua_ready())
	{
		::Msg("[coop-parity] not in a co-op world");
		return;
	}
	call_module("coop_parity", "command", [tag](lua_State* L)
	{
		lua_pushstring(L, tag ? tag : "");
		return 1;
	});
}

CallResult call_now(const char* module, const char* fn, int (*push)(lua_State* L, const void* ctx), const void* ctx)
{
	if (!lua_ready())
		return CallResult::NotReady;
	return call_module(module, fn, [push, ctx](lua_State* L) { return push(L, ctx); }) ? CallResult::Done : CallResult::Failed;
}

void print_status()
{
	const Stats& s = g_stats;
	::Msg("[coop-lua] events: sent %llu, received %llu, relayed %llu, delivered %llu", s.sent, s.received, s.relayed,
	    s.delivered);
	::Msg("[coop-lua] refused sends %llu (recent departures %llu), held for the host's rate %llu frames | dropped: "
	      "invalid %llu, recent departures %llu, sender not ready %llu, overflow %llu, stale %llu, world-only %llu",
	    s.send_rejected, s.send_recent_departure, s.send_held, s.drop_invalid, s.drop_recent_departure, s.drop_not_ready,
	    s.drop_overflow, s.drop_stale, s.drop_world_only);
	::Msg("[coop-lua] lua errors %llu, missing handlers %llu, chat lines shown %llu | queued: out %u, in %u, chat %u",
	    s.lua_errors, s.lua_missing, s.chat_delivered, (u32)g_outbox.size(), (u32)g_inbox.size(), (u32)g_chat.size());
	::Msg("[coop-lua] stash %u keys / %u bytes (dropped at session end %llu) | refusals %llu: shown %llu, failed %llu, "
	      "expired %llu, waiting %s",
	    (u32)g_stash.size(), (u32)g_stash_bytes, g_ui.stash_cleared, g_ui.rejections, g_ui.shown, g_ui.failed,
	    g_ui.expired, g_reject.pending ? "yes" : "no");
	::Msg("[coop-lua] menu: port %u, address '%s', host after loading %s, last error [%s] '%s'", u32(g_menu.port),
	    g_menu.address.c_str(), g_menu.pending ? "pending" : "no", g_menu.last_code.c_str(), g_menu.last_error.c_str());
	::Msg("[coop-lua] engine callbacks: queued %llu, delivered %llu, dropped %llu, refused %llu, waiting %u",
	    s.engine_events, s.engine_delivered, s.engine_dropped, s.engine_invalid, (u32)g_engine.size());
	if (lua_ready())
	{
		call_lua("print_status", [](lua_State*) { return 0; });
		call_module("coop_settings", "print_status", [](lua_State*) { return 0; }); // host-owned settings
	}
}
} // namespace script
} // namespace coop

#pragma optimize("s", on)
void coop_script_registrator::script_register(lua_State* L)
{
	module(L, "coop")
	[
		def("is_active", &coop::script::l_is_active),
		def("is_host", &coop::script::l_is_host),
		def("is_client", &coop::script::l_is_client),
		def("is_live", &coop::script::l_is_live),
		def("self_id", &coop::script::l_self_id)
	];
	// Functions with arguments are plain C functions: a wrong argument from an addon returns nil/false
	// instead of a luabind "no matching overload" error, which is fatal in this engine.
	coop::script::register_raw(L);
}
