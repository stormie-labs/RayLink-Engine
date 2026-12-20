// Anomaly Coop — Session implementation: handshake, routing, blobs, stats, NetSim.
// Single-threaded. User callbacks are never invoked from inside internal state changes: they are queued
// (m_pending) and run at safe points of update(), so a callback may freely call shutdown()/send()/kick().
// SEC-01: the Windows crypto (BCrypt) stays below under _WIN32; other platforms take the platform
// pair platform/coop_platform_crypto.{h,cpp} with the same bool contract.
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#else
#include "platform/coop_platform_crypto.h"
#endif

#include "coop_session.h"
#include "coop_bucket.h"
#include "coop_hash.h" // fnv1a32: player_key_hash
#include "coop_limits.h"
#include "coop_lua_errors.h" // LogBudget
#include "coop_transport.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <utility>

#ifdef _WIN32
#pragma comment(lib, "bcrypt.lib")
#endif

namespace coop
{
namespace
{
constexpr size_t kBlobChunkSize = 64 * 1024; // payload bytes per BlobChunk
constexpr size_t kBulkQueueBytes = 512 * 1024; // max Bulk-lane bytes alive (queued + unacked) per peer
constexpr uint64_t kMaxBlobBytes = 256ull * 1024 * 1024;
constexpr size_t kMaxIncomingBlobsPerPeer = 4;
constexpr size_t kMaxChatBytes = 1024;
constexpr size_t kMaxNickBytes = 48;
constexpr size_t kMaxPacketBytes = 16 * 1024 * 1024; // sanity limit for one game message
static_assert(LocalLink::kMaxPayloadBytes == kMaxPacketBytes, "F3a T4 R1 4: the LocalLink takes what send() takes");
constexpr uint32_t kPendingPeerSlots = 16; // transport slots beyond max_players so rejects can be delivered
constexpr int kMaxEventsPerUpdate = 8192;
constexpr uint32_t kShutdownMaxMs = 200;
constexpr uint32_t kDefaultConnectTimeoutMs = 10000;
constexpr uint32_t kDefaultPeerTimeoutMs = 15000;
// R1 I2 (ruling 10): a joined player's link that has not acknowledged anything for this long may be replaced by a
// new connection with the same key. A live link is pinged every 500 ms (Transport::ms_since_receive), a game that
// crashed or was closed is silent; restarting a game takes longer than this.
constexpr uint32_t kReplaceSilentLinkMs = 3000;
// A stretch in which this process did not pump its transport and its peers heard nothing for this long gets a line: twice ENet's
// ping interval, the shortest silence a peer's own count can show.
constexpr uint32_t kStallLineMs = 1000;
constexpr uint64_t kStallLineBurst = 20; // such lines in a session before the budget thins them (lua_errors::LogBudget)

uint64_t steady_ms()
{
	using namespace std::chrono;
	return uint64_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

#ifdef _WIN32
bool random_bytes(void* out, size_t size)
{
	return BCryptGenRandom(nullptr, static_cast<PUCHAR>(out), ULONG(size), BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}
#else
// SEC-01: the BCrypt call of the Windows build, moved to platform/coop_platform_crypto.cpp
// (SecRandomCopyBytes on macOS). The contract is the same: false on any refusal, and the caller's
// deterministic fallback (random_u64, generate_player_key) stays as it was.
bool random_bytes(void* out, size_t size) { return platform::random_bytes(out, size); }
#endif

uint64_t random_u64()
{
	uint64_t v = 0;
	if (!random_bytes(&v, sizeof(v)))
		v = steady_ms() * 0x9E3779B97F4A7C15ull;
	return v;
}

// Deterministic PRNG (splitmix64) for NetSim.
struct Rng
{
	uint64_t state = 0x9E3779B97F4A7C15ull;
	void seed(uint64_t s) { state = s ? s : 0x9E3779B97F4A7C15ull; }
	uint64_t next()
	{
		uint64_t z = (state += 0x9E3779B97F4A7C15ull);
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
		return z ^ (z >> 31);
	}
	double unit() { return double(next() >> 11) * (1.0 / 9007199254740992.0); }
	uint32_t below(uint32_t n) { return n ? uint32_t(next() % n) : 0; }
};

void utf8_truncate(std::string& s, size_t max_bytes)
{
	if (s.size() <= max_bytes)
		return;
	size_t cut = max_bytes;
	while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
		--cut;
	s.resize(cut);
}

std::string sanitize_nick(const std::string& in, const char* fallback)
{
	std::string s;
	s.reserve(in.size());
	// '"' goes too: the nick is written unquoted into ini texts (the proxy's custom data, [coop] nick = ...), and an odd
	// quote leaves CInifile reading to the end of the text - an R_ASSERT at the proxy's net_Spawn (L-1 report)
	for (unsigned char ch : in)
		if (ch >= 0x20 && ch != 0x7F && ch != '"')
			s.push_back(char(ch));
	utf8_truncate(s, kMaxNickBytes);
	return s.empty() ? std::string(fallback) : s;
}

// F2 T3c (T3b review I-2): a chat line reaches the log, the HUD and the console as it came, so a line break in it forged a
// line of the log and an escape or a bell went with it. A tab and the line breaks become a space, the other control
// characters (below 0x20, DEL) go; everything else, UTF-8 included, stays.
void sanitize_chat(std::string& s)
{
	std::string out;
	out.reserve(s.size());
	for (unsigned char ch : s)
	{
		if (ch == '\t' || ch == '\n' || ch == '\r')
			out.push_back(' ');
		else if (ch >= 0x20 && ch != 0x7F)
			out.push_back(char(ch));
	}
	s.swap(out);
}

// A line with nothing in it to read (empty, or blanks only after the cleaning) is no line: it is not relayed.
bool chat_blank(const std::string& s)
{
	return s.find_first_not_of(' ') == std::string::npos;
}

const uint32_t* crc_table()
{
	static const struct Table
	{
		uint32_t t[256];
		Table()
		{
			for (uint32_t i = 0; i < 256; ++i)
			{
				uint32_t c = i;
				for (int k = 0; k < 8; ++k)
					c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
				t[i] = c;
			}
		}
	} table;
	return table.t;
}

struct OutBlob
{
	uint32_t id = 0;
	uint32_t kind = 0;
	uint32_t epoch = 0; // world epoch when it was queued (R2 I1)
	std::vector<uint8_t> data;
	uint32_t crc = 0;
	size_t offset = 0;
	bool begun = false;
	bool cancelled = false; // R1 I4, R2 I1: cut at `offset`, its BlobEnd comes early
};

struct InBlob
{
	uint32_t kind = 0;
	uint32_t epoch = 0;
	uint64_t total = 0;
	uint32_t crc = 0;
	std::vector<uint8_t> data;
};

// A client's token bucket of one message type (Session::limit_rate), and whether a drop of it was logged yet.
struct RateBucket
{
	TokenBucket bucket;
	bool logged = false;
};

// One transport connection (host: every remote peer; client: the host).
struct Conn
{
	uint64_t serial = 0;
	net::PeerHandle peer = nullptr;
	PeerInfo info;
	bool hello_seen = false;
	std::unique_ptr<HelloMsg> pending_hello; // host waits for this connection's single rules echo
	std::optional<ContentRules> compared_rules; // final rules sent by the host
	uint64_t created_ms = 0;
	std::deque<OutBlob> out_blobs;
	std::map<uint32_t, InBlob> in_blobs;
	uint32_t epoch = 0; // host: the world epoch this client is in (Welcome, then its WorldEpoch); R2 I1
	std::map<uint16_t, RateBucket> rates; // host: R2 I4, by message type
	net::ByteCounterPtr bulk = std::make_shared<net::ByteCounter>();
	uint64_t out_due[size_t(Lane::Count)] = {}; // NetSim: keeps per-lane order under jitter
	uint64_t in_due[size_t(Lane::Count)] = {};
	bool trunk = false; // host: a connection of another Hello role than a player's, admitted by the part (SessionPart::admit)
	bool carried = false; // a carried host: its peer, no transport of his own (SessionPart::carry, Owner::carried_join)
	// The lines this connection logs once: a send the transport refused; its messages dropped as made in an older world (once
	// per epoch it is in); messages not sent to it while it is in an older world (once per its epoch and the host's).
	bool send_fail_logged = false;
	std::set<uint32_t> stale_in_logged;
	std::set<std::pair<uint32_t, uint32_t>> stale_out_logged;
};

struct PeerListNotice
{
	PeerId slot = kInvalidPeer;
	std::string reason;
};
} // namespace

// ============================================================================ Impl

struct Session::Impl final : SessionPart::Owner
{
	explicit Impl(Session& s) : m_self(s) {}

	Session& m_self;
	// H10 (A-S4Sb): the part one mode's layer added (Session::part), kept for the life of the Session. Declared before the
	// connections: it outlives them.
	std::unique_ptr<SessionPart> m_part;
	const void* m_part_kind = nullptr;
	Role m_role = Role::None;
	SessionConfig m_cfg;
	net::Transport m_tp;
	LogFn m_log;
	NetSim m_sim;
	Rng m_rng;
	uint64_t m_now = 0;

	std::vector<std::unique_ptr<Conn>> m_conns;
	uint64_t m_next_serial = 1;
	std::map<PeerId, Conn*> m_joined; // host: slot -> connection
	std::map<PeerId, Conn*> m_trunks; // host: the joined connections of another role (SessionPart::admit), no slots
	Session* m_carrier = nullptr; // a carried host: the session that carries it (SessionPart::carrier)
	Session::InFilter m_in_filter = nullptr; // Session::set_in_filter
	Conn* m_server = nullptr; // client: connection to the host

	// host
	// The host manifest is fixed for the session. A mismatch reports the same entries that produced the fingerprint.
	struct ContentComparison
	{
		ContentRules rules;
		ManifestView entries;
		uint64_t fingerprint;
	};
	std::deque<ContentComparison> m_content_comparisons;
	uint64_t m_session_token = 0;
	uint32_t m_max_players = 0; // host(): its config's (F5-SEAT-1: the mode says it); Session::max_players
	// host without a part: the console lines refused after the rate limit, for the life of this Session (the throttle of their log)
	uint64_t m_lines_refused = 0;
	// host, set by the game once, kept across sessions like the handlers
	std::set<uint32_t> m_client_blob_kinds; // R1 I3
	struct RateRule
	{
		uint32_t burst = 0;
		uint32_t refill_ms = 0;
	};
	std::map<uint16_t, RateRule> m_rates; // R2 I4, by message type

	// both: R2 I1
	uint32_t m_epoch = 0;

	// client
	enum class CState : uint8_t
	{
		Idle,
		Connecting,
		Joined
	};
	CState m_cstate = CState::Idle;
	PeerId m_self_id = kInvalidPeer;
	PeerInfo m_host_info;
	SessionMode m_host_mode = SessionMode::None; // protocol 33: the session's mode from the host's Welcome (Session::session_mode)
	uint32_t m_host_max_players = 0; // F5-SEAT-1: the seats the host's Welcome said, cut to kMaxPlayers (Session::max_players)
	std::map<PeerId, PeerInfo> m_remote; // other players, from PeerList
	bool m_self_host_rights = false; // protocol 31: the PeerList flag Operator on this client's own row
	std::string m_server_text;
	bool m_door_set = false;
	uint64_t m_door_since = 0; // the first update of this connection attempt: the door's wait counts from here
	bool m_busy_told = false; // the line "the host's game is busy" was written for this attempt
	bool m_transport_up = false;
	std::string m_end_code = kEndLost;
	// What a lost link's words say (connect_stage::lost_text): the last message taken from the host and when, and this process's
	// last stretch without service (its peers heard nothing) and the update that ended it.
	bool m_heard_any = false;
	uint16_t m_heard_type = 0;
	uint64_t m_heard_at = 0;
	uint64_t m_own_quiet_ms = 0;
	uint64_t m_own_quiet_at = 0;

	std::map<uint16_t, Handler> m_handlers;
	// The lines the session logs once until it ends (hard_stop forgets them), by kind and by what they are about: a message
	// type, a peer id, a pair of world epochs (made in << 32 | the host's). A connection keeps its own (Conn).
	enum class Once : uint8_t
	{
		UnknownType, // a core message nobody knows, or a game message without a handler
		NoPeerTunnel, // a Tunnel of a peer who is no player of a carried host's level
		NoPeerSend, // send() to a peer who is not joined
		ClientSendPeer, // a client's send() to another than the host
		HeldEvict, // the world gate's queue is full
		ServiceError, // ENet reported an error
		LocalInRefused,
		LocalOutRefused,
		LocalInNoHandler,
		LocalOutNoHandler,
		LocalStale, // the LocalLink dropped messages of an older world
	};
	std::set<std::pair<Once, uint64_t>> m_logged;
	std::set<std::string> m_logged_malformed; // a carried peer's malformed messages, by what was wrong
	lua_errors::LogBudget m_stall_lines{kStallLineBurst}; // keep_owner_stall; a new session starts it again (hard_stop)
	std::map<uint16_t, MsgStats> m_stats;
	uint32_t m_next_blob_id = 1;

	struct OutItem
	{
		uint64_t serial;
		Lane lane;
		net::Packet packet;
	};
	struct InItem
	{
		uint64_t serial;
		Lane lane;
		std::vector<uint8_t> bytes;
	};
	std::multimap<uint64_t, OutItem> m_out_q;
	std::multimap<uint64_t, InItem> m_in_q;

	std::deque<std::function<void()>> m_pending;
	bool m_running_pending = false;

	// Level-change review: game messages for a world that is not there (coop_world_gate.h)
	std::function<wgate::World()> m_world_fn;
	std::function<uint16_t()> m_world_level;
	online_reconcile::MarkerFence m_online_set_fence;
	wgate::HoldQueue m_held;
	bool m_gap_open = false; // the world was missing when a game message was due, and is not back yet
	uint64_t m_gaps = 0;
	uint64_t m_gap_dropped = 0; // dropped since the gap opened
	wgate::HoldStats m_gap_base; // m_held.stats() when the gap opened

	// F3a T4: the host player's LocalLink (coop_local_link.h), used while hosting. Its messages wait in the world gate like
	// a connection's, under a serial no connection has (connections count up from 1).
	LocalLink* m_local = nullptr;
	static constexpr uint64_t kFromLocalPlayer = ~0ull; // the host player -> the server's handlers
	static constexpr uint64_t kToLocalPlayer = ~0ull - 1; // the server -> the host player's handlers on the link

	// ------------------------------------------------------------------ logging / callbacks

	void logf(const char* fmt, ...)
	{
		if (!m_log)
			return;
		char buf[1024];
		std::memcpy(buf, "[coop] ", 7);
		va_list ap;
		va_start(ap, fmt);
		std::vsnprintf(buf + 7, sizeof(buf) - 7, fmt, ap);
		va_end(ap);
		buf[sizeof(buf) - 1] = 0;
		try
		{
			m_log(buf);
		}
		catch (...)
		{
		}
	}

	bool first_time(Once kind, uint64_t about = 0) { return m_logged.insert({kind, about}).second; }

	void emit(std::function<void()> fn) override { m_pending.push_back(std::move(fn)); }

	// ------------------------------------------------------------------ what the part may do (SessionPart::Owner)

	Session& session() override { return m_self; }
	void log(const char* line) override { logf("%s", line ? line : ""); }
	std::vector<PeerId> trunks() const override
	{
		std::vector<PeerId> out;
		for (const auto& kv : m_trunks)
			out.push_back(kv.first);
		return out;
	}
	bool trunk(PeerId id) const override { return m_trunks.count(id) != 0; }

	void carried_join(PeerId id, const std::string& nick) override
	{
		if (!m_carrier || m_role != Role::Host || m_joined.count(id))
			return;
		Conn* c = add_conn(nullptr);
		c->carried = true;
		c->info.id = id;
		c->info.state = PeerState::Joined;
		c->info.nick = nick;
		c->info.address = "through the host";
		c->epoch = m_epoch;
		m_joined[id] = c;
		logf("map server: peer %u '%s' is on this level", unsigned(id), nick.c_str());
		emit_peer_joined(c->info);
	}

	void carried_leave(PeerId id, const std::string& reason) override
	{
		const auto it = m_joined.find(id);
		if (!m_carrier || it == m_joined.end())
			return;
		Conn* c = it->second;
		remove_joined(*c, reason);
		drop_conn(c);
	}

	void carried_receive(PeerId from, Lane lane, const uint8_t* packet, size_t size) override
	{
		try
		{
			const auto it = m_joined.find(from);
			if (!m_carrier || it == m_joined.end() || size < 2)
			{
				if (first_time(Once::NoPeerTunnel, from))
					logf("a Tunnel of peer %u, who is no player of this level: dropped", unsigned(from));
				return;
			}
			dispatch(*it->second, lane, std::vector<uint8_t>(packet, packet + size));
		}
		catch (...)
		{
			logf("internal exception in virtual_receive() was suppressed");
		}
	}

	// Session::host of a host the part has `carrier` carry: no transport, no host player, the carrier's world epoch.
	bool host_carried(const SessionConfig& cfg, Session& carrier)
	{
		m_cfg = cfg;
		m_cfg.nick = sanitize_nick(cfg.nick, "Host");
		m_max_players = kMaxPlayers;
		m_carrier = &carrier;
		m_role = Role::Host;
		m_local = nullptr; // no host player here
		set_epoch(carrier.world_epoch());
		m_part->host_starts(&carrier); // it says what this host is
		return true;
	}

	void run_pending()
	{
		if (m_running_pending)
			return;
		m_running_pending = true;
		while (!m_pending.empty())
		{
			std::function<void()> fn = std::move(m_pending.front());
			m_pending.pop_front();
			try
			{
				fn();
			}
			catch (...)
			{
				logf("exception thrown by a user callback was ignored");
			}
		}
		m_running_pending = false;
	}

	void emit_peer_joined(const PeerInfo& pi)
	{
		emit([this, pi] {
			if (m_self.on_peer_joined)
				m_self.on_peer_joined(pi);
		});
	}

	void emit_peer_left(PeerId id, std::string reason)
	{
		emit([this, id, reason] {
			if (m_self.on_peer_left)
				m_self.on_peer_left(id, reason);
		});
	}

	// ------------------------------------------------------------------ the world gate

	wgate::World world_of() const { return m_world_fn ? m_world_fn() : wgate::World::Up; }
	uint16_t world_level() const { return m_world_level ? m_world_level() : kNoLevel; }

	// The handler of a game message, as game_message() always called it; F3a T4: one the session sent the host player
	// (serial kToLocalPlayer) runs his handler on the LocalLink.
	void run_handler(uint16_t type, PeerId from, uint64_t serial, const std::shared_ptr<std::vector<uint8_t>>& data)
	{
		Handler h; // copy: the handler may re-register itself
		if (serial == kToLocalPlayer)
		{
			if (!m_local)
				return;
			h = m_local->handler(static_cast<Msg>(type));
		}
		else
		{
			auto it = m_handlers.find(type);
			if (it == m_handlers.end())
				return;
			h = it->second;
		}
		if (!h)
			return;
		Reader r(data->data() + 2, data->size() - 2);
		h(from, r);
	}

	void open_gap(uint16_t type, wgate::World world)
	{
		if (m_gap_open)
			return;
		m_gap_open = true;
		++m_gaps;
		m_gap_dropped = 0;
		m_gap_base = m_held.stats();
		if (world == wgate::World::Hole)
			logf("no world here right now (a level is being built or torn down): game messages that need one wait for it, "
				 "the first is %s",
				msg_name(type));
		else if (world == wgate::World::Joining)
			logf("world joining: current lifecycle messages wait, other messages that need a world are dropped, first is %s",
				msg_name(type));
		else
			logf("this machine is not in the host's world: game messages that need one are dropped, the first is %s",
				msg_name(type));
	}

	void close_gap()
	{
		if (!m_gap_open)
			return;
		m_gap_open = false;
		const wgate::HoldStats& now = m_held.stats();
		logf("world is up again: %llu waiting message(s) ran, %llu void (made in an older world), %llu expired, %llu pushed "
			 "out, %llu from a player who left; %llu dropped while it was away",
			static_cast<unsigned long long>(now.replayed - m_gap_base.replayed),
			static_cast<unsigned long long>(now.void_epoch - m_gap_base.void_epoch),
			static_cast<unsigned long long>(now.expired - m_gap_base.expired),
			static_cast<unsigned long long>(now.evicted - m_gap_base.evicted),
			static_cast<unsigned long long>(now.gone - m_gap_base.gone), static_cast<unsigned long long>(m_gap_dropped));
	}

	// The world is up: what waited for it runs, in arrival order, in the epoch it was made in.
	void replay_held()
	{
		if (m_held.empty())
			return;
		m_held.drain(
			online_reconcile::Stamp{m_epoch, m_role == Role::Client ? world_level() : kNoLevel}, m_now,
			[this] { return m_role != Role::None && world_of() == wgate::World::Up; },
			[this](wgate::Held& h) {
				if (h.conn == kFromLocalPlayer || h.conn == kToLocalPlayer) // F3a T4: the host player, both ways
				{
					if (!m_local)
						return false; // the link was detached meanwhile: as a player who left
					run_handler(h.type, kHostPeer, h.conn, h.bytes);
					return true;
				}
				Conn* c = find_serial(h.conn);
				if (!c || !is_joined(*c))
					return false;
				run_handler(h.type, peer_id_of(*c), h.conn, h.bytes);
				return true;
			});
	}

	// Once per update: a gap or a queue with the world back is closed even if no game message follows.
	void tick_world()
	{
		if (m_role == Role::None || (!m_gap_open && m_held.empty()) || !m_world_fn || m_world_fn() != wgate::World::Up)
			return;
		emit([this] {
			replay_held();
			close_gap();
		});
	}

	void deliver_game(uint16_t type, PeerId from, uint64_t serial, online_reconcile::Stamp received,
		const std::shared_ptr<std::vector<uint8_t>>& data)
	{
		wgate::World world = world_of();
		if (world == wgate::World::Up && (!m_held.empty() || m_gap_open))
		{
			replay_held(); // what came before goes first
			close_gap();
			world = world_of(); // a replayed handler may have started something
		}
		const Msg msg = static_cast<Msg>(type);
		const bool joining_lifecycle = world == wgate::World::Joining && wgate::lifecycle(msg);
		const online_reconcile::Stamp current{m_epoch,
			joining_lifecycle || received.level != kNoLevel ? world_level() : kNoLevel};
		switch (wgate::decide(msg, world, received, current))
		{
		case wgate::Act::Run:
			run_handler(type, from, serial, data);
			break;
		case wgate::Act::Drop:
			++m_stats[type].world_dropped;
			if (world != wgate::World::Up)
			{
				open_gap(type, world);
				++m_gap_dropped;
			}
			break;
		case wgate::Act::Hold:
		{
			++m_stats[type].world_held;
			wgate::Held h;
			h.conn = serial;
			h.type = type;
			h.epoch = received.epoch;
			h.level = joining_lifecycle ? received.level : kNoLevel;
			h.at_ms = m_now;
			h.bytes = data;
			open_gap(type, world);
			if (m_held.push(std::move(h)) && first_time(Once::HeldEvict))
				logf("the queue of waiting game messages is full (%u entries, %u KiB): the oldest go first",
					unsigned(m_held.limits().max_entries), unsigned(m_held.limits().max_bytes / 1024));
			break;
		}
		}
	}

	// ------------------------------------------------------------------ stats

	void count_sent(uint16_t type, size_t bytes)
	{
		MsgStats& s = m_stats[type];
		++s.sent_count;
		s.sent_bytes += bytes;
	}

	void count_recv(uint16_t type, size_t bytes)
	{
		MsgStats& s = m_stats[type];
		++s.recv_count;
		s.recv_bytes += bytes;
	}

	// ------------------------------------------------------------------ connections

	Conn* add_conn(net::PeerHandle peer)
	{
		auto c = std::make_unique<Conn>();
		c->serial = m_next_serial++;
		c->peer = peer;
		c->created_ms = m_now;
		if (peer)
			m_tp.set_user(peer, c.get());
		m_conns.push_back(std::move(c));
		return m_conns.back().get();
	}

	Conn* conn_of(net::PeerHandle peer) { return static_cast<Conn*>(m_tp.user(peer)); }

	Conn* find_serial(uint64_t serial)
	{
		for (auto& c : m_conns)
			if (c->serial == serial)
				return c.get();
		return nullptr;
	}

	void drop_conn(Conn* c)
	{
		if (c->peer)
			m_tp.set_user(c->peer, nullptr);
		for (auto it = m_joined.begin(); it != m_joined.end();)
			it = (it->second == c) ? m_joined.erase(it) : std::next(it);
		for (auto it = m_trunks.begin(); it != m_trunks.end();)
			it = (it->second == c) ? m_trunks.erase(it) : std::next(it);
		if (m_server == c)
			m_server = nullptr;
		for (auto it = m_conns.begin(); it != m_conns.end(); ++it)
			if (it->get() == c)
			{
				m_conns.erase(it);
				break;
			}
	}

	// Host: connection for a joined slot. Client: the host connection once joined.
	Conn* joined_conn(PeerId id) const
	{
		if (m_role == Role::Host)
		{
			auto it = m_joined.find(id);
			if (it != m_joined.end())
				return it->second;
			auto trunk = m_trunks.find(id);
			return trunk == m_trunks.end() ? nullptr : trunk->second;
		}
		if (m_role == Role::Client && m_cstate == CState::Joined && id == kHostPeer)
			return m_server;
		return nullptr;
	}

	// ------------------------------------------------------------------ sending

	uint32_t sim_delay()
	{
		int64_t d = int64_t(m_sim.lag_ms);
		if (m_sim.jitter_ms)
			d += int64_t(m_rng.below(2 * m_sim.jitter_ms + 1)) - int64_t(m_sim.jitter_ms);
		return d < 0 ? 0u : uint32_t(d);
	}

	// Counts the packet, applies NetSim and hands it to the transport.
	void send_packet(Conn& c, Lane lane, uint16_t type, const uint8_t* a, size_t na, const uint8_t* b, size_t nb,
		bool bypass_sim)
	{
		if (c.carried)
		{
			carry_up(c, lane, type, a, na, b, nb);
			return;
		}
		if (!c.peer)
			return;
		const size_t total = 2 + na + nb;
		count_sent(type, total);
		const bool sim_on = !bypass_sim && m_sim.enabled();
		if (sim_on && lane == Lane::Unreliable && m_sim.loss > 0.f && m_rng.unit() < double(m_sim.loss))
			return; // dropped by the simulated network

		net::Packet pkt = net::Transport::make_packet(lane, type, a, na, b, nb, lane == Lane::Bulk ? c.bulk : nullptr);
		if (!pkt)
		{
			logf("cannot allocate packet %s (%zu bytes)", msg_name(type), total);
			return;
		}
		if (!bypass_sim && (sim_on || !m_out_q.empty()))
		{
			uint64_t due = m_now + (sim_on ? sim_delay() : 0u);
			uint64_t& last = c.out_due[size_t(lane)];
			due = std::max(due, last);
			last = due;
			m_out_q.emplace(due, OutItem{c.serial, lane, std::move(pkt)});
			return;
		}
		if (!m_tp.send(c.peer, lane, std::move(pkt)))
			send_failed(c, type);
	}

	void send_failed(Conn& c, uint16_t type)
	{
		if (c.send_fail_logged)
			return;
		c.send_fail_logged = true;
		logf("send %s to connection %llu failed (peer not connected)", msg_name(type), static_cast<unsigned long long>(c.serial));
	}

	// A host's message to the connections of `conns` (but `except`) that may have it, in their order: each as send_packet
	// sends it, the packet built once for all whom the transport takes it for at once (no NetSim, nothing waiting before it,
	// and a lane that counts no bytes per connection; a carried peer is the carrier's).
	void send_each(const std::map<PeerId, Conn*>& conns, PeerId except, Lane lane, uint16_t type, const Writer& w,
		std::optional<net::Transport::Fanout>& fanout)
	{
		const bool shared = lane != Lane::Bulk && !m_sim.enabled() && m_out_q.empty() && m_tp.active();
		for (const auto& kv : conns)
		{
			if (kv.first == except || !may_send(*kv.second, static_cast<Msg>(type)))
				continue;
			Conn& c = *kv.second;
			if (!shared || c.carried || !c.peer)
			{
				send_packet(c, lane, type, w.ptr(), w.size(), nullptr, 0, false);
				continue;
			}
			count_sent(type, 2 + w.size());
			if (!fanout)
			{
				fanout.emplace(m_tp, lane, net::Transport::make_packet(lane, type, w.ptr(), w.size(), nullptr, 0, nullptr));
				if (!*fanout)
				{
					fanout.reset();
					logf("cannot allocate packet %s (%zu bytes)", msg_name(type), 2 + w.size());
					continue;
				}
			}
			if (!fanout->send(c.peer))
				send_failed(c, type);
		}
	}

	// A carried host: a game message to one of its peers goes through the carrier, as its part wraps it (SessionPart::carry). Core
	// messages are the session's own: a carried peer gets none.
	void carry_up(Conn& c, Lane lane, uint16_t type, const uint8_t* a, size_t na, const uint8_t* b, size_t nb)
	{
		if (!m_carrier || !m_part || type < uint16_t(Msg::GameBase))
			return;
		const size_t sent = m_part->carry(c.info.id, lane, type, a, na, b, nb);
		if (sent)
			count_sent(type, sent);
	}

	void send_core(Conn& c, Msg type, const Writer& w, Lane lane = Lane::Reliable, bool bypass_sim = false)
	{
		send_packet(c, lane, uint16_t(type), w.ptr(), w.size(), nullptr, 0, bypass_sim);
	}

	void flush_out_q()
	{
		while (!m_out_q.empty() && m_out_q.begin()->first <= m_now)
		{
			OutItem item = std::move(m_out_q.begin()->second);
			m_out_q.erase(m_out_q.begin());
			Conn* c = find_serial(item.serial);
			if (c && c->peer)
				m_tp.send(c->peer, item.lane, std::move(item.packet));
		}
	}

	// ------------------------------------------------------------------ receive path

	void on_receive(Conn& c, uint8_t channel, std::vector<uint8_t>&& bytes)
	{
		const Lane lane = channel < uint8_t(Lane::Count) ? Lane(channel) : Lane::Reliable;
		const bool sim_on = m_sim.enabled();
		if (sim_on || !m_in_q.empty())
		{
			if (sim_on && lane == Lane::Unreliable && m_sim.loss > 0.f && m_rng.unit() < double(m_sim.loss))
				return;
			uint64_t due = m_now + (sim_on ? sim_delay() : 0u);
			uint64_t& last = c.in_due[size_t(lane)];
			due = std::max(due, last);
			last = due;
			m_in_q.emplace(due, InItem{c.serial, lane, std::move(bytes)});
			return;
		}
		dispatch(c, lane, std::move(bytes));
	}

	void pop_in_q()
	{
		while (m_tp.active() && !m_in_q.empty() && m_in_q.begin()->first <= m_now)
		{
			InItem item = std::move(m_in_q.begin()->second);
			m_in_q.erase(m_in_q.begin());
			Conn* c = find_serial(item.serial);
			if (c)
				dispatch(*c, item.lane, std::move(item.bytes));
			run_pending();
		}
	}

	// `c` must not be used by the caller after dispatch(): handlers may drop it.
	void dispatch(Conn& c, Lane lane, std::vector<uint8_t>&& bytes)
	{
		if (bytes.size() < 2)
		{
			malformed(c, "packet shorter than the type header");
			return;
		}
		const uint16_t type = uint16_t(bytes[0] | (uint16_t(bytes[1]) << 8));
		count_recv(type, bytes.size());
		if (&c == m_server) // a client: the last thing heard from the host, for the words of a lost link
		{
			m_heard_any = true;
			m_heard_type = type;
			m_heard_at = m_now;
		}

		if (type >= uint16_t(Msg::GameBase))
		{
			game_message(c, lane, type, std::move(bytes));
			return;
		}

		Reader r(bytes.data() + 2, bytes.size() - 2);
		const bool host = m_role == Role::Host;
		switch (static_cast<Msg>(type))
		{
		case Msg::Hello:
			if (host)
				host_hello(c, r);
			else
				malformed(c, "unexpected Hello");
			break;
		case Msg::ContentRules:
			if (!host)
			{
				client_content_rules(c, r);
			}
			else
			{
				malformed(c, "unexpected ContentRules");
			}
			break;
		case Msg::ContentFp:
			if (host)
			{
				host_content_fp(c, r);
			}
			else
			{
				malformed(c, "unexpected ContentFp");
			}
			break;
		case Msg::Welcome:
			if (!host)
				client_welcome(c, r);
			else
				malformed(c, "unexpected Welcome");
			break;
		case Msg::Reject:
			if (!host)
				client_reject(c, r);
			else
				malformed(c, "unexpected Reject");
			break;
		case Msg::PeerList:
			if (!host)
				client_peer_list(c, r);
			else
				malformed(c, "unexpected PeerList");
			break;
		case Msg::Bye:
			handle_bye(c, r);
			break;
		case Msg::Chat:
			handle_chat(c, r);
			break;
		case Msg::BlobBegin:
			blob_begin(c, r);
			break;
		case Msg::BlobChunk:
			blob_chunk(c, r);
			break;
		case Msg::BlobEnd:
			blob_end(c, r);
			break;
		case Msg::WorldEpoch:
			if (host)
				host_world_epoch(c, r);
			else
				malformed(c, "unexpected WorldEpoch");
			break;
		case Msg::OperatorCommand:
			if (host)
				host_operator_command(c, r);
			else
				malformed(c, "unexpected OperatorCommand");
			break;
		default:
			if (first_time(Once::UnknownType, type))
				logf("unknown core message %s dropped", msg_name(type));
			if (host)
				malformed(c, "unknown core message type");
			break;
		}
	}

	bool is_joined(const Conn& c) const
	{
		return m_role == Role::Host ? c.info.state == PeerState::Joined : m_cstate == CState::Joined;
	}

	PeerId peer_id_of(const Conn& c) const { return m_role == Role::Host ? c.info.id : kHostPeer; }

	void game_message(Conn& c, Lane lane, uint16_t type, std::vector<uint8_t>&& bytes)
	{
		if (!is_joined(c))
		{
			if (m_role == Role::Host)
				malformed(c, "game message before handshake");
			return;
		}
		// F0 final review: the join lifecycle goes one way (msg_sender). A SessionReset from a client reached the
		// host's handler: it wiped the host's sync state and made it a client. The host kicks the sender, a client
		// logs and ignores it (malformed).
		const bool host = m_role == Role::Host;
		const MsgSender sender = msg_sender(static_cast<Msg>(type));
		// Protocol 11: MsgSender::TrunkOnly is what a trunk sends the host (a map server, the world server): refused from everybody
		// else, on both roles, so that it can never pass as a message of either side. A Tunnel is the trunk's too, both ways (Either),
		// and on the host's side it comes from a trunk alone.
		const bool trunk = host && c.trunk;
		if ((sender == MsgSender::TrunkOnly && !trunk) || (host && !trunk && static_cast<Msg>(type) == Msg::Tunnel) ||
			sender == (host ? MsgSender::HostOnly : MsgSender::ClientOnly))
		{
			const std::string what =
				std::string("unexpected ") + msg_name(type) + (host ? " from a client" : " from the host");
			malformed(c, what.c_str());
			return;
		}
		if (m_role == Role::Host)
		{
			// R2 I1: made in a world that is gone (the client has not rejoined yet): not for this one.
			if (c.epoch != m_epoch)
			{
				if (c.stale_in_logged.insert(c.epoch).second)
					logf("host: %s from peer %u dropped: made in world epoch %u, the host is in world epoch %u",
						msg_name(type), unsigned(c.info.id), unsigned(c.epoch), unsigned(m_epoch));
				return;
			}
			if (!c.trunk)
			{
				if (!within_rate(c, type))
					return;
				if (m_in_filter && !m_in_filter(c.info.id, static_cast<Msg>(type), lane, bytes.data(), bytes.size()))
					return;
			}
		}
		if (m_handlers.find(type) == m_handlers.end())
		{
			if (first_time(Once::UnknownType, type))
				logf("no handler for message %s (0x%04X), dropping", msg_name(type), unsigned(type));
			return;
		}
		const PeerId from = peer_id_of(c);
		auto data = std::make_shared<std::vector<uint8_t>>(std::move(bytes));
		const uint64_t serial = c.serial;
		// The client knows the target from its own join state, not from entity ids in the payload.
		const online_reconcile::Stamp received{m_epoch,
			!host && wgate::lifecycle(static_cast<Msg>(type)) && world_of() == wgate::World::Joining ? world_level() : kNoLevel};
		// Level-change review: the handler runs when the world it needs is there (deliver_game, coop_world_gate.h)
		emit([this, type, from, serial, received, data] { deliver_game(type, from, serial, received, data); });
	}

	// ------------------------------------------------------------------ F3a T4: the LocalLink of the host player

	// One message of the link, either way, as game_message() takes a joined peer's: the sender rule of the side that gets
	// it, a handler there, then the world gate. The host player is a client: what only the host sends is refused from him,
	// what only a client sends is refused toward him (logged once per type; nobody is kicked). TrunkOnly never passes. No
	// rate limit, no epoch check: the link is always in this world.
	void local_message(bool to_server, Msg msg, std::vector<uint8_t>& payload)
	{
		const uint16_t type = static_cast<uint16_t>(msg);
		const MsgSender sender = msg_sender(msg);
		if (sender == MsgSender::TrunkOnly || sender == (to_server ? MsgSender::HostOnly : MsgSender::ClientOnly))
		{
			if (first_time(to_server ? Once::LocalInRefused : Once::LocalOutRefused, type))
				logf(to_server ? "host: %s from the host player over the local link refused: a client does not send it"
							   : "host: %s to the host player over the local link refused: a client does not take it",
					msg_name(type));
			return;
		}
		const bool handled = to_server ? m_handlers.find(type) != m_handlers.end() : bool(m_local->handler(msg));
		if (!handled)
		{
			if (first_time(to_server ? Once::LocalInNoHandler : Once::LocalOutNoHandler, type))
				logf(to_server ? "no handler for message %s (0x%04X) of the host player, dropping"
							   : "the host player has no handler for message %s (0x%04X), dropping",
					msg_name(type), unsigned(type));
			return;
		}
		// the packet as the world gate keeps it: the 2-byte type header, then the payload
		auto data = std::make_shared<std::vector<uint8_t>>();
		data->reserve(2 + payload.size());
		data->push_back(uint8_t(type & 0xFF));
		data->push_back(uint8_t(type >> 8));
		data->insert(data->end(), payload.begin(), payload.end());
		const uint64_t serial = to_server ? kFromLocalPlayer : kToLocalPlayer;
		const uint32_t epoch = m_epoch;
		emit([this, type, serial, epoch, data] { deliver_game(type, kHostPeer, serial, {epoch}, data); });
	}

	// Once per update while hosting: what each direction of the link had queued before this pump runs, the host player's
	// messages first; what the handlers push meanwhile waits for the next update (one hop per update, no reentrancy).
	void pump_local()
	{
		if (m_role != Role::Host || !m_local)
			return;
		// Both drains only queue the messages (emit): no handler runs before both directions are taken, so whatever a
		// handler pushes, either way, is left for the next update.
		// R1 1: only what was made in this world epoch; the rest is of a world that is gone (as game_message drops a
		// client's message of another epoch at receipt).
		const uint64_t stale_before = m_local->stats().stale;
		m_local->drain_server(m_epoch, [this](LocalLink::Packet& p) { local_message(true, p.type, p.payload); });
		m_local->drain_client(m_epoch, [this](LocalLink::Packet& p) { local_message(false, p.type, p.payload); });
		const uint64_t stale = m_local->stats().stale - stale_before;
		const uint32_t made_in = m_local->stats().stale_epoch;
		if (stale && first_time(Once::LocalStale, uint64_t(made_in) << 32 | m_epoch))
			logf("host: %llu message(s) of the local link dropped: made in world epoch %u, the host is in world epoch %u",
				static_cast<unsigned long long>(stale), unsigned(made_in), unsigned(m_epoch));
		run_pending();
	}

	// R1 1: the world epoch of the session, and of the pushes into its LocalLink from now on.
	void set_epoch(uint32_t epoch)
	{
		m_epoch = epoch;
		if (m_local)
			m_local->set_epoch(epoch);
	}

	// Host: true if the client may send one more `type` now (its token bucket: one token a refill_ms, up to burst); else
	// counted, logged, false.
	bool within_rate(Conn& c, uint16_t type)
	{
		const auto rule = m_rates.find(type);
		if (rule == m_rates.end())
			return true;
		RateBucket& b = c.rates[type];
		const double refill_ms = double(rule->second.refill_ms);
		b.bucket.refill(m_now, double(rule->second.burst), [refill_ms](uint64_t elapsed) { return double(elapsed) / refill_ms; });
		if (b.bucket.take())
			return true;
		const uint64_t drops = ++m_stats[type].rate_dropped; // every drop counts (coop_status)
		// a drop is logged the first time per client and type, then at every 100th drop of the type
		if (!b.logged || drops % 100 == 0)
		{
			b.logged = true;
			logf("host: rate limit: %s from peer %u '%s' dropped (%llu of this type so far; more than %u in a row, then one "
				 "per %u ms)",
				msg_name(type), unsigned(c.info.id), c.info.nick.c_str(), static_cast<unsigned long long>(drops),
				unsigned(rule->second.burst), unsigned(rule->second.refill_ms));
		}
		return false;
	}

	// Host: a game message goes to a client only in the world epoch it is in; SessionReset tells it the new one. A client
	// still in the old world must not apply the new world's changes to it.
	bool may_send(Conn& c, Msg type)
	{
		if (m_role != Role::Host || c.epoch == m_epoch || type == Msg::SessionReset)
			return true;
		if (c.stale_out_logged.insert({c.epoch, m_epoch}).second)
			logf("host: game messages to peer %u are not sent until it rejoins: it is in world epoch %u, the host in "
				 "world epoch %u (first: %s)",
				unsigned(c.info.id), unsigned(c.epoch), unsigned(m_epoch), msg_name(type));
		return false;
	}

	// Host: a client tells which world it is in now (it got SessionReset and rejoins). It can neither go back nor
	// be in a world the host has not made.
	void host_world_epoch(Conn& c, Reader& r)
	{
		if (c.info.state != PeerState::Joined)
		{
			malformed(c, "WorldEpoch before handshake");
			return;
		}
		const uint32_t epoch = r.u32();
		if (!r.ok())
		{
			malformed(c, "WorldEpoch");
			return;
		}
		if (epoch > m_epoch || epoch < c.epoch)
		{
			malformed(c, epoch > m_epoch ? "WorldEpoch of a world the host has not made" : "WorldEpoch going back");
			return;
		}
		if (epoch != c.epoch)
			logf("host: peer %u is in world epoch %u now", unsigned(c.info.id), unsigned(epoch));
		c.epoch = epoch;
	}

	// R1 I4, R2 I1: cancels the queued blobs of `c` that `match`. One not begun is forgotten; one streaming ends at
	// the chunks already sent, its BlobEnd follows and the receiver drops what it got. (A blob whose every byte is
	// already sent cannot be taken back: it completes, and the receiver's epoch check is the last word.)
	template <class Match>
	void cancel_blobs(Conn& c, Match match, const char* why)
	{
		for (auto it = c.out_blobs.begin(); it != c.out_blobs.end();)
		{
			OutBlob& b = *it;
			if (b.cancelled || !match(b))
			{
				++it;
				continue;
			}
			logf("blob %u (kind %u) for peer %u cancelled after %zu of %zu bytes: %s", unsigned(b.id),
				unsigned(b.kind), unsigned(peer_id_of(c)), b.offset, b.data.size(), why);
			if (!b.begun)
			{
				it = c.out_blobs.erase(it);
				continue;
			}
			b.cancelled = true;
			b.data.resize(b.offset);
			b.data.shrink_to_fit();
			++it;
		}
	}

	// Malformed message. Host: kick the sender. Client: log and ignore.
	void malformed(Conn& c, const char* what)
	{
		if (c.carried)
		{
			// a map server kicks nobody: the host's process checked him at receipt, this is a message of a bug
			if (m_logged_malformed.insert(what).second)
				logf("malformed message from virtual peer %u ignored: %s", unsigned(c.info.id), what);
			return;
		}
		if (m_role == Role::Host)
		{
			std::string text = std::string("Malformed message: ") + what;
			if (c.info.state == PeerState::Joined)
				kick_conn(c, RejectReason::Malformed, text);
			else if (c.info.state == PeerState::Connecting)
				reject_conn(c, RejectReason::Malformed, text, nullptr);
		}
		else
			logf("malformed message from host ignored: %s", what);
	}

	// ------------------------------------------------------------------ transport events

	void handle_event(net::Event& ev)
	{
		switch (ev.type)
		{
		case net::Event::Type::Connect:
			on_connect(ev.peer);
			break;
		case net::Event::Type::Disconnect:
			on_disconnect(ev.peer, ev.goodbye);
			break;
		case net::Event::Type::Receive:
		{
			Conn* c = conn_of(ev.peer);
			if (c)
				on_receive(*c, ev.channel, std::move(ev.bytes));
			break;
		}
		default:
			break;
		}
	}

	void on_connect(net::PeerHandle peer)
	{
		if (m_role == Role::Host)
		{
			Conn* c = add_conn(peer);
			c->info.state = PeerState::Connecting;
			c->info.address = m_tp.address_of(peer);
			m_tp.set_timeouts(peer, m_cfg.peer_timeout_ms);
			logf("host: transport connection %llu from %s", static_cast<unsigned long long>(c->serial),
				c->info.address.c_str());
			return;
		}
		if (m_role == Role::Client && m_server && m_server->peer == peer)
		{
			m_transport_up = true;
			m_tp.set_timeouts(peer, m_cfg.peer_timeout_ms);
			HelloMsg h;
			h.protocol = kProtocolVersion;
			h.build_id = m_cfg.build_id;
			h.rules = m_cfg.content_rules;
			h.content_fp = content_fingerprint(m_cfg.manifest, h.rules);
			h.key = m_cfg.key;
			h.nick = m_cfg.nick;
			h.role = m_cfg.hello_role;
			std::memcpy(h.token, m_cfg.hello_token.data(), kHelloTokenSize);
			Writer w;
			h.write(w);
			send_core(*m_server, Msg::Hello, w);
			m_server->hello_seen = true;
			logf("client: connected to %s, hello sent", m_server_text.c_str());
		}
	}

	// How a transport connection that was up ended, for its line: the other side's goodbye, or ENet's silence timeout (on_connect gave
	// every connection m_cfg.peer_timeout_ms). The line carries the steady clock, the one all processes of a machine share.
	void log_link_end(const char* whose, bool goodbye)
	{
		const unsigned long long at = steady_ms();
		if (goodbye)
			logf("%s was closed by the other side (steady clock %llu ms)", whose, at);
		else
			logf("%s timed out: nothing acknowledged for %u ms or more (steady clock %llu ms)", whose,
				unsigned(m_cfg.peer_timeout_ms), at);
	}

	void on_disconnect(net::PeerHandle peer, bool goodbye)
	{
		Conn* c = conn_of(peer);
		if (!c)
			return;
		if (m_role == Role::Host)
		{
			if (c->info.state == PeerState::Joined)
			{
				char whose[96];
				std::snprintf(whose, sizeof(whose), "host: transport connection %llu of peer %u",
					static_cast<unsigned long long>(c->serial), unsigned(c->info.id));
				log_link_end(whose, goodbye);
				remove_joined(*c, "connection lost");
			}
			else if (c->info.state == PeerState::Connecting)
				logf("host: connection %llu closed before the handshake finished",
					static_cast<unsigned long long>(c->serial));
			drop_conn(c);
			return;
		}
		if (m_role == Role::Client && c == m_server)
		{
			if (m_transport_up)
				log_link_end(("client: the transport connection to " + m_server_text).c_str(), goodbye);
			if (m_cstate == CState::Connecting)
			{
				if (m_transport_up)
					fail_client("connection to host lost before the handshake finished", kEndNoWelcome);
				else
					fail_client("cannot connect to " + m_server_text + ": no response from host", kEndNoResponse);
			}
			else // ENet's silence timeout handed out at least peer_timeout_ms without an acknowledgement
				fail_client(connect_stage::lost_text(loss(goodbye, m_cfg.peer_timeout_ms)));
		}
	}

	// A client's joined link to the host is lost now: what the player is told. `silent_ms`: how long the host acknowledged nothing.
	// This process's own silent stretch counts when the host said nothing after it: the host may have let this client go for it.
	connect_stage::Loss loss(bool closed, uint64_t silent_ms) const
	{
		connect_stage::Loss l;
		l.closed = closed;
		l.silent_ms = silent_ms;
		if (m_heard_any)
		{
			l.last = msg_name(m_heard_type);
			l.last_ago_ms = m_now >= m_heard_at ? m_now - m_heard_at : 0;
		}
		if (m_own_quiet_ms && (!m_heard_any || m_heard_at <= m_own_quiet_at))
			l.own_quiet_ms = m_own_quiet_ms;
		return l;
	}

	// ------------------------------------------------------------------ host: handshake

	void reject_conn(Conn& c, RejectReason reason, const std::string& text, const ContentComparison* compared)
	{
		RejectMsg rm;
		rm.reason = reason;
		rm.text = text;
		if (compared)
		{
			rm.rules = compared->rules;
			rm.host_manifest = copy_manifest_entries(compared->entries);
		}
		Writer w;
		rm.write(w);
		send_core(c, Msg::Reject, w);
		logf("reject peer %llu: %s (%s)", static_cast<unsigned long long>(c.serial), reject_reason_name(reason),
			text.c_str());
		c.info.state = PeerState::Leaving;
		m_tp.disconnect_later(c.peer);
	}

	void host_hello(Conn& c, Reader& r)
	{
		if (c.info.state != PeerState::Connecting || c.hello_seen)
		{
			malformed(c, "Hello outside of the handshake");
			return;
		}
		c.hello_seen = true;

		// Protocol first, from a copy of the reader, so that a future layout change still gets a clean reject.
		{
			Reader peek(r.cursor(), r.remaining());
			const uint32_t proto = peek.u32();
			if (!peek.ok())
			{
				malformed(c, "Hello too short");
				return;
			}
			if (proto != kProtocolVersion)
			{
				char text[256];
				std::snprintf(text, sizeof(text),
					"Protocol version mismatch: the host uses version %u, you use version %u. "
					"Install the same Anomaly Coop version as the host.",
					unsigned(kProtocolVersion), unsigned(proto));
				reject_conn(c, RejectReason::ProtocolMismatch, text, nullptr);
				return;
			}
		}

		HelloMsg h;
		size_t peer_patterns = 0;
		if (!h.read(r, &peer_patterns))
		{
			malformed(c, "Hello");
			return;
		}

		if (h.build_id != m_cfg.build_id)
		{
			reject_conn(c, RejectReason::BuildMismatch,
				"Game build mismatch: the host runs build '" + m_cfg.build_id + "', you run '" + h.build_id +
					"'. Install the same Anomaly Coop build as the host.",
				nullptr);
			return;
		}
		if (peer_patterns > ContentRules::kMaxPeerPatterns)
		{
			reject_conn(c, RejectReason::ContentMismatch, "too many content patterns from this player (" +
				std::to_string(peer_patterns) + ", at most " + std::to_string(ContentRules::kMaxPeerPatterns) + ")", nullptr);
			return;
		}
		ContentRules combined = union_rules(m_cfg.content_rules, h.rules);
		if (combined.local.size() > ContentRules::kMaxPatterns || combined.check.size() > ContentRules::kMaxPatterns)
		{
			reject_conn(c, RejectReason::ContentMismatch, "combined content declarations exceed " +
				std::to_string(ContentRules::kMaxPatterns) + " patterns per list", nullptr);
			return;
		}
		if (combined == h.rules)
		{
			compare_and_admit(c, h, combined, h.content_fp);
			return;
		}
		Writer offer;
		ContentRulesMsg{combined}.write(offer);
		c.compared_rules = std::move(combined);
		c.pending_hello = std::make_unique<HelloMsg>(std::move(h));
		send_core(c, Msg::ContentRules, offer);
		logf("host: asking peer %llu to compare content with %zu local / %zu check patterns",
			static_cast<unsigned long long>(c.serial), c.compared_rules->local.size(), c.compared_rules->check.size());
	}

	void host_content_fp(Conn& c, Reader& r)
	{
		if (c.info.state != PeerState::Connecting || !c.pending_hello)
		{
			malformed(c, "ContentFp without pending content rules");
			return;
		}
		if (!within_rate(c, uint16_t(Msg::ContentFp)))
		{
			return;
		}
		ContentFpMsg answer;
		if (!answer.read(r) || r.remaining())
		{
			malformed(c, "ContentFp");
			return;
		}
		if (answer.rules != *c.compared_rules)
		{
			malformed(c, "content rules echo");
			return;
		}
		auto hello = std::move(c.pending_hello);
		c.compared_rules.reset();
		compare_and_admit(c, *hello, answer.rules, answer.content_fp);
	}

	bool set_config(const SessionConfig& cfg, std::string* err)
	{
		if (!cfg.content_rules.fits_wire())
		{
			const char* why = "invalid content declarations (maximum 1024 patterns per list and 200 bytes per pattern)";
			logf("%s", why);
			if (err)
			{
				*err = why;
			}
			return false;
		}
		m_cfg = cfg;
		return true;
	}

	const ContentComparison& host_comparison(const ContentRules& rules)
	{
		for (const auto& cached : m_content_comparisons)
		{
			if (cached.rules == rules)
			{
				return cached;
			}
		}
		auto entries = content_compared_entries(m_cfg.manifest, rules);
		const uint64_t fp = manifest_entries_fingerprint(entries);
		if (m_content_comparisons.size() == 4)
		{
			m_content_comparisons.pop_front();
		}
		m_content_comparisons.push_back({rules, std::move(entries), fp});
		return m_content_comparisons.back();
	}

	void compare_and_admit(Conn& c, const HelloMsg& h, const ContentRules& rules, uint64_t fp)
	{
		const auto& compared = host_comparison(rules);
		if (fp != compared.fingerprint)
		{
			reject_conn(c, RejectReason::ContentMismatch,
				"Your game files differ from the host's. Match the files in the comparison list.", &compared);
			return;
		}
		if (h.role != kHelloRolePlayer)
		{
			host_trunk_hello(c, h);
			return;
		}
		// DuplicateKey = the host's own key (a game folder copied from the host) or a joined player's key whose
		// link is alive (below). No advice to delete the key: a player who follows it on the wrong PC loses his
		// character.
		if (h.key == m_cfg.key)
		{
			reject_conn(c, RejectReason::DuplicateKey,
				"Your player key (appdata\\coop_player.key) is the same as the host's: your game folder was "
				"probably copied from the host's. The host and every player need keys of their own.",
				nullptr);
			return;
		}
		// R1 I2 (ruling 10): a joined player's key again. His old link silent for kReplaceSilentLinkMs = that player
		// back before the link timed out (his game crashed or was restarted): the new connection replaces the old
		// one, his character stays his. A live old link keeps its place and the new one is refused (a second game
		// with the same key folder). Before the size check: a returning player takes his own place in a full session.
		Conn* previous = nullptr;
		for (const auto& kv : m_joined)
			if (kv.second->info.key == h.key)
				previous = kv.second;
		if (previous)
		{
			const uint32_t silent_ms = m_tp.ms_since_receive(previous->peer);
			if (silent_ms < kReplaceSilentLinkMs)
			{
				reject_conn(c, RejectReason::DuplicateKey,
					"A player with your player key (appdata\\coop_player.key) is in this session right now. If that "
					"is your other game, close it and connect again. If your game folder is a copy of that player's, "
					"the copy needs a key of its own: characters belong to keys.",
					nullptr);
				return;
			}
			logf("host: peer %u '%s' silent for %u ms connects again from %s: the old link is replaced",
				unsigned(previous->info.id), previous->info.nick.c_str(), unsigned(silent_ms), c.info.address.c_str());
			kick_conn(*previous, RejectReason::Kicked, "connection replaced: the same player key reconnected");
		}
		// protocol 31: max_players counts the seats that play; a world server's own seat is not one (limits::client_capacity).
		// The part may keep the last place for a holder of the host's rights who is not in: a session filled by other players
		// would have nobody who may kick or restore (SessionPart::holds_place).
		const bool place_held = m_part && m_part->holds_place(c.info.address, h, rights_joined());
		if (m_joined.size() + (place_held ? 1 : 0) >= limits::client_capacity(m_max_players, m_cfg.host_plays))
		{
			reject_conn(c, RejectReason::SessionFull,
				"The session is full (" + std::to_string(m_max_players) + " players).", nullptr);
			return;
		}

		PeerId slot = 1;
		while (m_joined.count(slot))
			++slot;
		c.info.id = slot;
		c.info.state = PeerState::Joined;
		c.info.key = h.key;
		c.info.nick = sanitize_nick(h.nick, ("Player" + std::to_string(slot)).c_str());
		c.info.host_rights = m_part && m_part->rights_of(c.info, h); // protocol 31; the Welcome is the same whatever it says
		c.epoch = m_epoch; // R2 I1: a newcomer is in the world the host serves now
		m_joined[slot] = &c;

		WelcomeMsg w;
		w.slot = slot;
		w.session_token = m_session_token;
		w.host_nick = m_cfg.nick;
		w.max_players = m_max_players;
		w.world_epoch = m_epoch;
		w.flags = welcome_flags();
		w.mode = welcome_mode(); // protocol 33
		Writer ww;
		w.write(ww);
		send_core(c, Msg::Welcome, ww);

		logf("host: peer %u '%s' joined from %s", unsigned(slot), c.info.nick.c_str(), c.info.address.c_str());
		emit_peer_joined(c.info);
		broadcast_peer_list({});
	}

	// A Hello of another role than a player's: the part says whether it comes and under which id (SessionPart::admit). It takes the
	// place of a joined trunk with that id (a new process started for it). Without a part nobody of another role comes in: no token
	// was issued by this session.
	void host_trunk_hello(Conn& c, const HelloMsg& h)
	{
		if (!m_part)
		{
			reject_conn(c, RejectReason::Kicked, "This token was not issued by this session.", nullptr);
			return;
		}
		const SessionPart::Admission a = m_part->admit(c.info.address, h);
		if (!a.accept)
		{
			reject_conn(c, a.reason, a.text, nullptr);
			return;
		}
		if (a.id == kInvalidPeer || a.id < kMaxPeerSlots)
		{
			// an id of the players' numbering is no trunk's: a bug of the part, never a place
			logf("! host: the part admitted a trunk as peer %u, an id of the players: refused", unsigned(a.id));
			reject_conn(c, RejectReason::Kicked, "This session cannot take this connection.", nullptr);
			return;
		}
		const PeerId id = a.id;
		const auto old = m_trunks.find(id);
		if (old != m_trunks.end())
			kick_conn(*old->second, RejectReason::Kicked, a.replaced);
		c.info.id = id;
		c.info.state = PeerState::Joined;
		c.info.key = h.key;
		c.info.nick = sanitize_nick(h.nick, a.nick.c_str());
		c.epoch = m_epoch;
		c.trunk = true;
		m_trunks[id] = &c;

		WelcomeMsg w;
		w.slot = id;
		w.session_token = m_session_token;
		w.host_nick = m_cfg.nick;
		w.max_players = m_max_players;
		w.world_epoch = m_epoch;
		w.flags = welcome_flags();
		w.mode = welcome_mode(); // protocol 33: a trunk is of this session
		Writer ww;
		w.write(ww);
		send_core(c, Msg::Welcome, ww);
		m_part->trunk_joined(id, c.info.address);
		broadcast_peer_list({});
	}

	// Protocol 31: what the Welcome says of the host's own seat.
	uint8_t welcome_flags() const { return m_cfg.host_plays ? uint8_t(WelcomeMsg::HostSeatPlays) : uint8_t(0); }
	// Protocol 33: the mode explicitly configured by the host that sends this Welcome.
	SessionMode welcome_mode() const { return m_cfg.mode; }

	// Protocol 31: a joined player holds the host's rights (PeerInfo::host_rights).
	bool rights_joined() const
	{
		for (const auto& kv : m_joined)
			if (kv.second->info.host_rights)
				return true;
		return false;
	}

	// Host: one console line of a player. The rate first (a token of the row OperatorCommand), then the
	// part judges the sender, the length and the list (SessionPart::console_line). Without a part nobody holds the host's rights:
	// every line is refused as a line of a player without them, counted, the first and every 100th logged; the sender is not kicked
	// and gets no answer.
	void host_operator_command(Conn& c, Reader& r)
	{
		OperatorCommandMsg msg;
		if (c.info.state != PeerState::Joined || !msg.read(r))
		{
			malformed(c, "OperatorCommand");
			return;
		}
		if (!within_rate(c, uint16_t(Msg::OperatorCommand)))
			return;
		if (m_part)
		{
			m_part->console_line(c.info, c.info.host_rights && !c.trunk && !c.carried, msg.line);
			return;
		}
		++m_lines_refused;
		if (m_lines_refused != 1 && m_lines_refused % 100 != 0)
			return; // one line for the first refusal and for every 100th: a player cannot fill the log with them
		std::string shown = msg.line.substr(0, 64);
		sanitize_chat(shown);
		logf("host: operator command from peer %u '%s' refused (not_operator): '%s'%s", unsigned(c.info.id), c.info.nick.c_str(),
			shown.c_str(), msg.line.size() > 64 ? "..." : "");
	}

	void broadcast_peer_list(const std::vector<PeerListNotice>& departed)
	{
		Writer w;
		w.varu(m_joined.size());
		for (const auto& kv : m_joined)
		{
			PeerListEntry e;
			e.slot = kv.first;
			e.nick = kv.second->info.nick;
			e.key_hash = player_key_hash(kv.second->info.key);
			e.flags = kv.second->info.host_rights ? uint8_t(PeerListEntry::Operator) : uint8_t(0);
			e.write(w);
		}
		w.varu(departed.size());
		for (const PeerListNotice& d : departed)
		{
			w.u32(d.slot);
			w.str(d.reason);
		}
		for (const auto& kv : m_joined)
			send_core(*kv.second, Msg::PeerList, w);
		for (const auto& kv : m_trunks)
			send_core(*kv.second, Msg::PeerList, w); // a trunk knows the players by it (a map server names those of its level)
	}

	// Host: a joined client is gone (Bye, kick or transport loss).
	void remove_joined(Conn& c, const std::string& reason)
	{
		if (c.info.state != PeerState::Joined)
			return;
		const PeerId id = c.info.id;
		c.info.state = PeerState::Leaving;
		if (c.trunk)
		{
			m_trunks.erase(id);
			if (m_part)
				m_part->trunk_left(id, reason);
			return;
		}
		m_joined.erase(id);
		logf("host: peer %u '%s' left: %s", unsigned(id), c.info.nick.c_str(), reason.c_str());
		emit_peer_left(id, reason);
		if (!c.carried)
			broadcast_peer_list({PeerListNotice{id, reason}});
	}

	void kick_conn(Conn& c, RejectReason reason, const std::string& text)
	{
		if (c.info.state != PeerState::Joined)
			return;
		if (c.carried)
		{
			// he is the world server's to kick: a map server has no way to him but the message it was going to refuse
			logf("virtual peer %u is not kicked here: %s", unsigned(c.info.id), text.c_str());
			return;
		}
		RejectMsg rm;
		rm.reason = reason;
		rm.text = text;
		Writer w;
		rm.write(w);
		send_core(c, Msg::Reject, w);
		logf("host: kick peer %u: %s (%s)", unsigned(c.info.id), reject_reason_name(reason), text.c_str());
		remove_joined(c, text.empty() ? std::string(reject_reason_name(reason)) : text);
		m_tp.disconnect_later(c.peer);
	}

	void handle_bye(Conn& c, Reader& r)
	{
		const std::string reason = r.str();
		if (!r.ok())
		{
			if (m_role == Role::Host)
			{
				malformed(c, "Bye");
				return;
			}
		}
		if (m_role == Role::Host)
		{
			// The sender is leaving: forget it now, silently reset the transport peer.
			remove_joined(c, reason);
			m_tp.reset(c.peer);
			drop_conn(&c);
			return;
		}
		if (&c == m_server)
			fail_client(reason.empty() ? std::string("host closed the session") : reason, kEndHostLeft);
	}

	// ------------------------------------------------------------------ client: handshake

	void client_welcome(Conn& c, Reader& r)
	{
		if (&c != m_server || m_cstate != CState::Connecting)
			return;
		WelcomeMsg w;
		if (!w.read(r) || w.slot == kInvalidPeer || w.slot == kHostPeer)
		{
			fail_client("protocol error: malformed Welcome from host", kEndNoWelcome);
			return;
		}
		m_cstate = CState::Joined;
		m_self_id = w.slot;
		set_epoch(w.world_epoch); // R2 I1: the world the host serves; the game moves it on with SessionReset
		m_host_info = PeerInfo();
		m_host_info.id = kHostPeer;
		m_host_info.state = PeerState::Joined;
		m_host_info.nick = w.host_nick;
		m_host_info.address = m_server_text;
		m_host_info.plays = (w.flags & WelcomeMsg::HostSeatPlays) != 0; // protocol 31
		m_host_mode = w.mode; // protocol 33 (WelcomeMsg::read took Coop or Server only): before any game message runs
		m_host_max_players = std::min<uint32_t>(w.max_players, kMaxPlayers); // F5-SEAT-1: the host's number, never past the wire's
		m_self_host_rights = false; // the PeerList says
		c.info = m_host_info;
		logf("client: welcome from '%s', my slot is %u, session %s", w.host_nick.c_str(), unsigned(w.slot),
			session_mode_name(m_host_mode));
		emit([this, w] {
			if (m_self.on_welcome)
				m_self.on_welcome(w);
		});
	}

	void client_content_rules(Conn& c, Reader& r)
	{
		if (&c != m_server || m_cstate != CState::Connecting || !c.hello_seen || c.compared_rules)
		{
			logf("client: ignored ContentRules outside the pending handshake");
			return;
		}
		ContentRulesMsg offer;
		if (!offer.read(r) || r.remaining() || union_rules(m_cfg.content_rules, offer.rules) != offer.rules)
		{
			malformed(c, "ContentRules");
			return;
		}
		c.compared_rules = std::move(offer.rules);
		const ContentRules& rules = *c.compared_rules;
		Writer w;
		ContentFpMsg{rules, content_fingerprint(m_cfg.manifest, rules)}.write(w);
		send_core(c, Msg::ContentFp, w);
		logf("client: the host compares content with %zu local / %zu check patterns (its declarations add some)",
			rules.local.size(), rules.check.size());
	}

	void client_reject(Conn& c, Reader& r)
	{
		if (&c != m_server)
			return;
		RejectMsg rm;
		if (!rm.read(r))
		{
			fail_client("protocol error: malformed Reject from host", m_cstate == CState::Connecting ? kEndNoWelcome : kEndLost);
			return;
		}
		if (m_cstate == CState::Connecting)
		{
			ManifestDiff diff;
			if (rm.reason == RejectReason::ContentMismatch)
			{
				diff = diff_manifests(content_filtered(m_cfg.manifest, rm.rules), rm.host_manifest);
			}
			logf("client: rejected by host: %s (%s)", reject_reason_name(rm.reason), rm.text.c_str());
			hard_stop(true);
			emit([this, rm, diff] {
				if (m_self.on_rejected)
					m_self.on_rejected(rm, diff);
			});
			return;
		}
		// Kicked after having joined.
		std::string reason = reject_reason_name(rm.reason);
		if (!rm.text.empty())
			reason += ": " + rm.text;
		fail_client(reason, reject_reason_name(rm.reason));
	}

	void client_peer_list(Conn& c, Reader& r)
	{
		if (&c != m_server || m_cstate != CState::Joined)
			return;
		std::map<PeerId, PeerListEntry> entries;
		const uint64_t count = r.varu();
		if (!r.ok() || count > r.remaining() / PeerListEntry::kMinWire)
		{
			malformed(c, "PeerList");
			return;
		}
		for (uint64_t i = 0; i < count; ++i)
		{
			PeerListEntry e;
			if (!e.read(r))
			{
				malformed(c, "PeerList");
				return;
			}
			entries[e.slot] = e;
		}
		std::map<PeerId, std::string> departed;
		const uint64_t dcount = r.varu();
		if (!r.ok() || dcount > r.remaining() / 5)
		{
			malformed(c, "PeerList");
			return;
		}
		for (uint64_t i = 0; i < dcount; ++i)
		{
			const PeerId slot = r.u32();
			std::string reason = r.str();
			if (!r.ok())
				break;
			departed[slot] = std::move(reason);
		}
		if (!r.ok())
		{
			malformed(c, "PeerList");
			return;
		}

		for (auto it = m_remote.begin(); it != m_remote.end();)
		{
			const PeerId id = it->first;
			if (entries.count(id) && !departed.count(id))
			{
				++it;
				continue;
			}
			const auto d = departed.find(id);
			emit_peer_left(id, d != departed.end() && !d->second.empty() ? d->second : std::string("left the session"));
			it = m_remote.erase(it);
		}
		for (const auto& kv : entries)
		{
			const PeerId id = kv.first;
			const bool rights = (kv.second.flags & PeerListEntry::Operator) != 0; // protocol 31
			if (id == m_self_id)
				m_self_host_rights = rights;
			if (id == m_self_id || id == kHostPeer)
				continue;
			auto it = m_remote.find(id);
			if (it != m_remote.end())
			{
				it->second.nick = kv.second.nick;
				it->second.host_rights = rights;
				continue;
			}
			PeerInfo pi;
			pi.id = id;
			pi.state = PeerState::Joined;
			pi.nick = kv.second.nick;
			pi.host_rights = rights;
			m_remote[id] = pi;
			emit_peer_joined(pi);
		}
	}

	// Client: tear everything down and report on_disconnected.
	void fail_client(std::string reason, const char* code = kEndLost)
	{
		logf("client: disconnected: %s", reason.c_str());
		m_end_code = code;
		hard_stop(true);
		emit([this, reason] {
			if (m_self.on_disconnected)
				m_self.on_disconnected(reason);
		});
	}

	// ------------------------------------------------------------------ chat

	void handle_chat(Conn& c, Reader& r)
	{
		if (m_role == Role::Host)
		{
			std::string text = r.str();
			if (!r.ok() || c.info.state != PeerState::Joined)
			{
				malformed(c, "Chat");
				return;
			}
			// F2 T3c (T3b review I-2): Chat is a core message, within_rate never saw it (game_message only). A line over the
			// client's row (kClientRateRules Chat) goes no further: no copy to the others, no log line, no Lua on_chat.
			if (!within_rate(c, uint16_t(Msg::Chat)))
				return;
			sanitize_chat(text);
			utf8_truncate(text, kMaxChatBytes);
			if (chat_blank(text))
				return; // nothing but control characters and blanks
			const PeerId from = c.info.id;
			Writer w;
			w.u32(from);
			w.str(text);
			for (const auto& kv : m_joined)
				if (kv.first != from)
					send_core(*kv.second, Msg::Chat, w);
			emit([this, from, text] {
				if (m_self.on_chat)
					m_self.on_chat(from, text);
			});
			return;
		}
		if (&c != m_server || m_cstate != CState::Joined)
			return;
		const PeerId from = r.u32();
		std::string text = r.str();
		if (!r.ok())
		{
			malformed(c, "Chat");
			return;
		}
		sanitize_chat(text); // F2 T3c: the host cleans what it relays, a client does not rely on that
		if (chat_blank(text))
			return;
		emit([this, from, text] {
			if (m_self.on_chat)
				m_self.on_chat(from, text);
		});
	}

	// ------------------------------------------------------------------ blobs

	void blob_begin(Conn& c, Reader& r)
	{
		if (!is_joined(c))
		{
			malformed(c, "BlobBegin before handshake");
			return;
		}
		const uint32_t id = r.u32();
		const uint32_t kind = r.u32();
		const uint64_t total = r.u64();
		const uint32_t crc = r.u32();
		const uint32_t epoch = r.u32();
		if (!r.ok() || total > kMaxBlobBytes || c.in_blobs.count(id))
		{
			malformed(c, "BlobBegin");
			return;
		}
		if (m_role == Role::Host)
		{
			// R1 I3: a client announces any kind and size it likes. The host takes only what its game asked for, in
			// sizes it can afford to buffer.
			char what[160];
			if (!m_client_blob_kinds.count(kind))
			{
				std::snprintf(what, sizeof(what), "BlobBegin: blob kind %u is not accepted from clients", unsigned(kind));
				malformed(c, what);
				return;
			}
			if (total > kMaxClientBlobBytes)
			{
				std::snprintf(what, sizeof(what), "BlobBegin: a blob of %llu bytes is over the client limit of %llu",
					static_cast<unsigned long long>(total), static_cast<unsigned long long>(kMaxClientBlobBytes));
				malformed(c, what);
				return;
			}
			uint64_t in_flight = total;
			for (const auto& kv : c.in_blobs)
				in_flight += kv.second.total;
			if (in_flight > kMaxClientBlobBytesInFlight)
			{
				std::snprintf(what, sizeof(what), "BlobBegin: too many unfinished blob bytes (%llu, the limit is %llu)",
					static_cast<unsigned long long>(in_flight),
					static_cast<unsigned long long>(kMaxClientBlobBytesInFlight));
				malformed(c, what);
				return;
			}
		}
		if (c.in_blobs.size() >= kMaxIncomingBlobsPerPeer)
		{
			malformed(c, "BlobBegin: too many unfinished blobs");
			return;
		}
		InBlob b;
		b.kind = kind;
		b.epoch = epoch;
		b.total = total;
		b.crc = crc;
		if (m_role == Role::Client) // the host is trusted, a client announcing a size is not
			b.data.reserve(size_t(total));
		c.in_blobs.emplace(id, std::move(b));
	}

	void blob_chunk(Conn& c, Reader& r)
	{
		const uint32_t id = r.u32();
		auto it = r.ok() ? c.in_blobs.find(id) : c.in_blobs.end();
		if (it == c.in_blobs.end())
		{
			malformed(c, "BlobChunk for an unknown blob");
			return;
		}
		InBlob& b = it->second;
		const size_t n = r.remaining();
		if (b.data.size() + n > b.total)
		{
			c.in_blobs.erase(it);
			malformed(c, "BlobChunk beyond announced size");
			return;
		}
		b.data.insert(b.data.end(), r.cursor(), r.cursor() + n);
		const PeerId from = peer_id_of(c);
		const uint32_t kind = b.kind;
		const uint64_t done = b.data.size();
		const uint64_t total = b.total;
		emit([this, from, id, kind, done, total] {
			if (m_self.on_blob_progress)
				m_self.on_blob_progress(from, id, kind, done, total);
		});
	}

	void blob_end(Conn& c, Reader& r)
	{
		const uint32_t id = r.u32();
		auto it = r.ok() ? c.in_blobs.find(id) : c.in_blobs.end();
		if (it == c.in_blobs.end())
		{
			malformed(c, "BlobEnd for an unknown blob");
			return;
		}
		InBlob b = std::move(it->second);
		c.in_blobs.erase(it);
		const PeerId from = peer_id_of(c);
		if (b.data.size() != b.total)
		{
			logf("blob %u from peer %u dropped: got %zu of %llu bytes", unsigned(id), unsigned(from), b.data.size(),
				static_cast<unsigned long long>(b.total));
			return;
		}
		if (b.epoch != m_epoch)
		{
			// R2 I1: a world save of a world that is gone (this side already rejoins the new one).
			logf("blob %u (kind %u) from peer %u dropped: made in world epoch %u, this side is in world epoch %u",
				unsigned(id), unsigned(b.kind), unsigned(from), unsigned(b.epoch), unsigned(m_epoch));
			return;
		}
		const uint32_t got = crc32(b.data.data(), b.data.size());
		if (got != b.crc)
		{
			logf("blob %u from peer %u dropped: CRC mismatch (expected %08X, got %08X)", unsigned(id), unsigned(from),
				unsigned(b.crc), unsigned(got));
			return;
		}
		auto data = std::make_shared<std::vector<uint8_t>>(std::move(b.data));
		const uint32_t kind = b.kind;
		emit([this, from, id, kind, data] {
			if (m_self.on_blob_complete)
				m_self.on_blob_complete(from, id, kind, *data);
		});
	}

	// Tops up the Bulk lane of every peer while less than kBulkQueueBytes are alive for it.
	void topup_blobs()
	{
		for (auto& cp : m_conns)
		{
			Conn& c = *cp;
			if (c.out_blobs.empty() || !is_joined(c))
				continue;
			while (!c.out_blobs.empty() && c.bulk->bytes < kBulkQueueBytes)
			{
				OutBlob& b = c.out_blobs.front();
				if (!b.begun)
				{
					Writer w;
					w.u32(b.id);
					w.u32(b.kind);
					w.u64(b.data.size());
					w.u32(b.crc);
					w.u32(b.epoch);
					send_core(c, Msg::BlobBegin, w, Lane::Bulk);
					b.begun = true;
				}
				if (b.offset < b.data.size())
				{
					const size_t n = std::min(kBlobChunkSize, b.data.size() - b.offset);
					uint8_t hdr[4] = {uint8_t(b.id), uint8_t(b.id >> 8), uint8_t(b.id >> 16), uint8_t(b.id >> 24)};
					send_packet(c, Lane::Bulk, uint16_t(Msg::BlobChunk), hdr, sizeof(hdr), b.data.data() + b.offset, n,
						false);
					b.offset += n;
				}
				else
				{
					Writer w;
					w.u32(b.id);
					send_core(c, Msg::BlobEnd, w, Lane::Bulk);
					c.out_blobs.pop_front();
				}
			}
		}
	}

	// ------------------------------------------------------------------ periodic work

	void timers()
	{
		if (m_role == Role::Host)
		{
			std::vector<Conn*> expired;
			for (auto& cp : m_conns)
			{
				Conn& c = *cp;
				if (c.info.state == PeerState::Joined)
				{
					c.info.rtt_ms = m_tp.rtt_ms(c.peer);
					c.info.packet_loss = m_tp.packet_loss(c.peer);
				}
				else if (c.info.state == PeerState::Connecting && m_now >= c.created_ms &&
					m_now - c.created_ms >= m_cfg.connect_timeout_ms)
					expired.push_back(&c);
			}
			for (Conn* c : expired)
			{
				logf("host: connection %llu dropped: no %s within %u ms", static_cast<unsigned long long>(c->serial),
					c->pending_hello ? "content fingerprint" : "Hello", unsigned(m_cfg.connect_timeout_ms));
				m_tp.disconnect_now(c->peer);
				drop_conn(c);
			}
			return;
		}
		if (m_role == Role::Client)
		{
			if (m_server && m_cstate == CState::Joined)
			{
				m_host_info.rtt_ms = m_tp.rtt_ms(m_server->peer);
				m_host_info.packet_loss = m_tp.packet_loss(m_server->peer);
			}
			if (m_cstate == CState::Connecting && m_door_set && m_now >= m_door_since)
				check_door(m_now - m_door_since);
		}
	}

	// A client at the door `waited_ms` after its first update. A host whose transport keeps answering is busy (a load, a save: its
	// link hold answers for it), and its Welcome is waited for up to busy_host_wait_ms; one that answers nothing is given up at the
	// connect timeout. A failure says its stage (kEndNoResponse, kEndNoWelcome).
	void check_door(uint64_t waited_ms)
	{
		const uint32_t heard = m_transport_up && m_server ? m_tp.ms_since_receive(m_server->peer) : UINT32_MAX;
		const connect_stage::Door door =
			connect_stage::at_door(waited_ms, m_cfg.connect_timeout_ms, m_cfg.busy_host_wait_ms, m_transport_up, heard);
		if (door == connect_stage::Door::Wait)
		{
			if (waited_ms >= m_cfg.connect_timeout_ms && !m_busy_told)
			{
				m_busy_told = true;
				logf("client: no Welcome from host %s within %u ms, but its transport answers (last %u ms ago): its game is busy "
					 "(a load or a save), this client waits for it up to %u ms in all",
					m_server_text.c_str(), unsigned(m_cfg.connect_timeout_ms), unsigned(heard), unsigned(m_cfg.busy_host_wait_ms));
			}
			return;
		}
		fail_client(connect_stage::door_text(door, m_server_text, waited_ms, heard),
			door == connect_stage::Door::NoResponse ? kEndNoResponse : kEndNoWelcome);
	}

	// The pump just ended a stretch in which this process did not pump its transport (a frame or a window message that blocked the
	// game's thread), and nobody serviced the link for its last kStallLineMs or more: no hold kept it, its peers heard nothing (their
	// silence timeout counts from there). The stretch is kept for the words of a link lost after it (loss), and gets one line with the
	// steady clock, so that a link lost then can be laid beside what this machine did, and, on a client, whether the host has
	// answered since.
	void keep_owner_stall()
	{
		const net::Transport::OwnerStall st = m_tp.take_owner_stall();
		if (st.quiet_ms < kStallLineMs)
			return;
		m_own_quiet_ms = st.quiet_ms;
		m_own_quiet_at = m_now;
		if (!m_stall_lines.allow())
			return;
		char heard[64] = "";
		if (m_role == Role::Client && m_server && m_server->peer)
		{
			const uint32_t ms = m_tp.ms_since_receive(m_server->peer);
			if (ms != UINT32_MAX)
				std::snprintf(heard, sizeof(heard), "; the host was last heard %u ms ago", unsigned(ms));
		}
		logf("this process did not pump the network for %u ms (steady clock %llu to %llu ms): its peers heard nothing from it for "
			 "the last %u ms%s (%llu such stretches in this session)",
			unsigned(st.ms), static_cast<unsigned long long>(st.from_ms), static_cast<unsigned long long>(st.from_ms + st.ms),
			unsigned(st.quiet_ms), heard, static_cast<unsigned long long>(m_stall_lines.count()));
	}

	void pump()
	{
		net::Event ev;
		for (int i = 0; i < kMaxEventsPerUpdate && m_tp.active(); ++i)
		{
			const int rc = m_tp.service(ev);
			if (rc < 0)
			{
				if (first_time(Once::ServiceError))
					logf("transport error reported by ENet");
				break;
			}
			if (rc == 0)
				break;
			handle_event(ev);
			run_pending();
		}
	}

	void update(uint64_t now_ms)
	{
		m_now = now_ms;
		tick_world();
		if (!m_tp.active())
		{
			run_pending();
			return;
		}
		if (m_role == Role::Client && !m_door_set)
		{
			m_door_set = true;
			m_door_since = m_now;
		}
		flush_out_q();
		pump();
		keep_owner_stall();
		pop_in_q();
		if (!m_tp.active())
		{
			run_pending();
			return;
		}
		timers();
		run_pending();
		if (!m_tp.active())
			return;
		pump_local(); // F3a T4: the host player's LocalLink, once per update (coop_local_link.h)
		if (!m_tp.active())
			return;
		topup_blobs();
		m_tp.flush();
		run_pending();
	}

	// ------------------------------------------------------------------ teardown

	// Drops all connections and the transport without any waiting. `notify` sends a transport-level
	// disconnect to every peer (not used after a graceful Bye: it could overtake the Bye in the receiver).
	void hard_stop(bool notify)
	{
		if (notify)
			for (auto& c : m_conns)
				if (c->peer)
					m_tp.disconnect_now(c->peer);
		m_out_q.clear();
		m_in_q.clear();
		m_held.clear(); // the world they waited for belongs to a session that is over
		m_held.reset_stats();
		m_online_set_fence.reset();
		m_logged.clear(); // the next session logs its own first lines
		m_logged_malformed.clear();
		m_stall_lines = lua_errors::LogBudget(kStallLineBurst);
		if (m_local)
			m_local->clear_queues(); // discard the host player's queued messages in both directions
		m_gap_open = false;
		for (auto& c : m_conns)
			if (c->peer)
				m_tp.set_user(c->peer, nullptr);
		m_conns.clear();
		m_content_comparisons.clear();
		m_joined.clear();
		m_trunks.clear();
		m_carrier = nullptr;
		if (m_part)
			m_part->ended(); // what it gave out for this session goes (SessionPart::ended)
		m_remote.clear();
		m_server = nullptr;
		m_tp.destroy();
		m_role = Role::None;
		m_cstate = CState::Idle;
		m_self_id = kInvalidPeer;
		m_host_info = PeerInfo();
		m_host_mode = SessionMode::None; // protocol 33: the next session says its own
		m_host_max_players = 0; // F5-SEAT-1: so do its seats
		m_self_host_rights = false;
		forget_attempt();
	}

	// A client's next attempt starts at a new door and has heard nothing yet.
	void forget_attempt()
	{
		m_door_set = false;
		m_door_since = 0;
		m_busy_told = false;
		m_transport_up = false;
		m_heard_any = false;
		m_heard_type = 0;
		m_heard_at = 0;
		m_own_quiet_ms = 0;
		m_own_quiet_at = 0;
	}

	void graceful_close(const std::string& reason)
	{
		Writer w;
		w.str(reason);
		std::vector<net::PeerHandle> waiting;
		for (auto& cp : m_conns)
		{
			Conn& c = *cp;
			if (c.carried)
				continue;
			if (is_joined(c))
			{
				send_packet(c, Lane::Reliable, uint16_t(Msg::Bye), w.ptr(), w.size(), nullptr, 0, true);
				waiting.push_back(c.peer);
			}
			else if (c.peer)
				m_tp.disconnect_now(c.peer);
		}
		if (waiting.empty())
			return;
		m_tp.flush();

		net::Event ev;
		auto all = [this, &waiting](bool (net::Transport::*pred)(net::PeerHandle) const) {
			for (net::PeerHandle p : waiting)
				if (!(m_tp.*pred)(p))
					return false;
			return true;
		};
		// Phase 1: everything transmitted at least once.
		const uint64_t start = steady_ms();
		while (!all(&net::Transport::outgoing_idle) && steady_ms() - start < kShutdownMaxMs)
			m_tp.service(ev, 1);
		// Phase 2: give the Bye a chance to be acknowledged (and retransmitted once) on a real network.
		uint32_t max_rtt = 0;
		for (net::PeerHandle p : waiting)
			max_rtt = std::max(max_rtt, m_tp.rtt_ms(p));
		const uint64_t ack_deadline = std::min<uint64_t>(start + kShutdownMaxMs, steady_ms() + 4ull * max_rtt + 20);
		while (!all(&net::Transport::all_acked) && steady_ms() < ack_deadline)
			m_tp.service(ev, 1);
	}
};

// ============================================================================ Session

Session::Session() : m(std::make_unique<Impl>(*this)) {}

Session::~Session()
{
	shutdown("session destroyed");
}

bool Session::host(const SessionConfig& cfg, std::string* err)
{
	Impl& s = *m;
	try
	{
		if (s.m_role != Role::None)
		{
			if (err)
				*err = "session is already active";
			return false;
		}
		// SESSION-MODE (rv_SESSION-MODE blocker): every start says its mode, a carried one too (a map server: MapServerMode::configure)
		if (cfg.mode == SessionMode::None)
		{
			const char* e = "the session's mode was not configured";
			s.logf("host: not hosting: %s", e);
			if (err)
				*err = e;
			return false;
		}
		// H10: a host its part has another session carry (a map server's level, srv::SessionSrv): no transport of its own, its
		// peers are the part's (SessionPart::Owner::carried_join), what goes to one the part carries. Its mode is the carrier's (its
		// world's Welcome), and the seat rule below is a listening host's.
		if (Session* carrier = s.m_part ? s.m_part->carrier() : nullptr)
			return s.host_carried(cfg, *carrier);
		// protocol 33: the mode its Welcome says goes with its seat (a client refuses a Welcome where they disagree)
		if (cfg.mode != session_mode_of_seat(cfg.host_plays))
		{
			const std::string e = "the session's mode (" + std::to_string(unsigned(cfg.mode)) +
				") is not the one of its seat: a co-op host plays, a world server's seat does not";
			s.logf("host: not hosting: %s", e.c_str());
			if (err)
				*err = e;
			return false;
		}
		// F5-SEAT-1: how many seats play is the mode's to say (SessionConfig::max_players has no default): a start that said none hosts
		// nothing, rather than a number of another mode
		if (cfg.max_players == 0)
		{
			const std::string e = "the session's seats (max_players) were not said by its mode";
			s.logf("host: not hosting: %s", e.c_str());
			if (err)
				*err = e;
			return false;
		}
		if (!s.set_config(cfg, err))
		{
			return false;
		}
		s.m_cfg.nick = sanitize_nick(cfg.nick, "Host");
		if (!s.m_cfg.connect_timeout_ms)
			s.m_cfg.connect_timeout_ms = kDefaultConnectTimeoutMs;
		if (!s.m_cfg.peer_timeout_ms)
			s.m_cfg.peer_timeout_ms = kDefaultPeerTimeoutMs;
		s.m_max_players = std::min<uint32_t>(cfg.max_players, kMaxPlayers); // 1 .. the wire's seats (0 was refused above)
		s.m_rng.seed(0x5EEDC00Full ^ (uint64_t(player_key_hash(cfg.key)) << 20));
		if (s.m_part)
			s.m_part->host_starts(nullptr); // its own transport: the part takes what it needs of this host (SessionPart)

		std::string e;
		// F3a: the players, the trunks (a world server's map servers), and room for the refusals of whoever else knocks
		if (!s.m_tp.listen(cfg.port, limits::client_capacity(s.m_max_players, cfg.host_plays) + kTrunkSlots + kPendingPeerSlots, &e))
		{
			s.logf("host: cannot listen on port %u: %s", unsigned(cfg.port), e.c_str());
			if (err)
				*err = e;
			return false;
		}
		s.m_role = Role::Host;
		s.m_content_comparisons.clear();
		s.m_session_token = random_u64();
		s.set_epoch(0);
		s.logf("host: listening on 0.0.0.0:%u", unsigned(cfg.port));
		return true;
	}
	catch (...)
	{
		s.m_tp.destroy();
		s.m_role = Role::None;
		if (err)
			*err = "internal error while starting the host";
		return false;
	}
}

bool Session::connect(const SessionConfig& cfg, const std::string& address, uint16_t port, std::string* err)
{
	Impl& s = *m;
	try
	{
		if (s.m_role != Role::None)
		{
			if (err)
				*err = "session is already active";
			return false;
		}
		if (!s.set_config(cfg, err))
		{
			return false;
		}
		s.m_cfg.nick = sanitize_nick(cfg.nick, ""); // empty is fine: the host names the player after the slot
		if (!s.m_cfg.connect_timeout_ms)
			s.m_cfg.connect_timeout_ms = kDefaultConnectTimeoutMs;
		if (!s.m_cfg.peer_timeout_ms)
			s.m_cfg.peer_timeout_ms = kDefaultPeerTimeoutMs;
		s.m_rng.seed(0xC11E17ull ^ (uint64_t(player_key_hash(cfg.key)) << 20));

		std::string e;
		net::PeerHandle peer = s.m_tp.connect(address, port, &e);
		if (!peer)
		{
			s.logf("client: cannot connect to %s:%u: %s", address.c_str(), unsigned(port), e.c_str());
			if (err)
				*err = e;
			return false;
		}
		s.m_role = Role::Client;
		s.m_cstate = Impl::CState::Connecting;
		s.set_epoch(0);
		s.forget_attempt();
		s.m_end_code = kEndLost;
		s.m_server_text = address + ":" + std::to_string(unsigned(port));
		Conn* c = s.add_conn(peer);
		c->info.id = kHostPeer;
		c->info.state = PeerState::Connecting;
		c->info.address = s.m_server_text;
		s.m_server = c;
		s.logf("client: connecting to %s", s.m_server_text.c_str());
		return true;
	}
	catch (...)
	{
		s.hard_stop(false);
		if (err)
			*err = "internal error while connecting";
		return false;
	}
}

SessionPart* Session::part(const void* kind, std::unique_ptr<SessionPart> (*make)())
{
	Impl& s = *m;
	if (s.m_part)
		return s.m_part_kind == kind ? s.m_part.get() : nullptr;
	if (!kind || !make)
		return nullptr;
	std::unique_ptr<SessionPart> made = make();
	if (!made)
		return nullptr;
	s.m_part = std::move(made);
	s.m_part_kind = kind;
	s.m_part->attached(s);
	return s.m_part.get();
}

bool Session::joined(PeerId id) const
{
	return m->joined_conn(id) != nullptr;
}

void Session::shutdown(const char* reason)
{
	Impl& s = *m;
	try
	{
		if (s.m_role == Role::None)
		{
			s.m_pending.clear();
			return;
		}
		const std::string why = reason ? reason : "";
		s.logf("shutdown: %s", why.c_str());
		s.graceful_close(why);
	}
	catch (...)
	{
	}
	s.hard_stop(false);
	s.m_pending.clear();
}

void Session::update(uint64_t now_ms)
{
	try
	{
		m->update(now_ms);
	}
	catch (...)
	{
		m->logf("internal exception in update() was suppressed");
	}
}

Role Session::role() const
{
	return m->m_role;
}

SessionMode Session::session_mode() const
{
	const Impl& s = *m;
	switch (s.m_role)
	{
	case Role::Host: return s.m_carrier ? s.m_carrier->session_mode() : s.welcome_mode();
	case Role::Client: return s.m_cstate == Impl::CState::Joined ? s.m_host_mode : SessionMode::None;
	case Role::None: break;
	}
	return SessionMode::None;
}

uint32_t Session::max_players() const
{
	const Impl& s = *m;
	switch (s.m_role)
	{
	case Role::Host: return s.m_carrier ? s.m_carrier->max_players() : s.m_max_players;
	case Role::Client: return s.m_cstate == Impl::CState::Joined ? s.m_host_max_players : 0;
	case Role::None: break;
	}
	return 0;
}

uint16_t Session::listen_port() const
{
	return m->m_cfg.port;
}

PeerId Session::self() const
{
	switch (m->m_role)
	{
	case Role::Host: return m->m_carrier ? m->m_carrier->self() : kHostPeer;
	case Role::Client: return m->m_cstate == Impl::CState::Joined ? m->m_self_id : kInvalidPeer;
	default: return kInvalidPeer;
	}
}

bool Session::is_active() const
{
	switch (m->m_role)
	{
	case Role::Host: return m->m_carrier ? m->m_carrier->is_active() : m->m_tp.active();
	case Role::Client: return m->m_cstate == Impl::CState::Joined;
	default: return false;
	}
}

std::vector<PeerInfo> Session::peers() const
{
	std::vector<PeerInfo> out;
	if (m->m_role == Role::Host)
	{
		for (const auto& kv : m->m_joined)
			out.push_back(kv.second->info);
	}
	else if (m->m_role == Role::Client && m->m_cstate == Impl::CState::Joined)
	{
		out.push_back(m->m_host_info);
		for (const auto& kv : m->m_remote)
			out.push_back(kv.second);
	}
	return out;
}

void Session::visit_joined(void (*visit)(void* fn, const PeerInfo& p), void* fn) const
{
	if (m->m_role == Role::Host)
	{
		for (const auto& kv : m->m_joined)
			visit(fn, kv.second->info);
	}
	else if (m->m_role == Role::Client && m->m_cstate == Impl::CState::Joined)
	{
		visit(fn, m->m_host_info);
		for (const auto& kv : m->m_remote)
			visit(fn, kv.second);
	}
}

size_t Session::joined_count() const
{
	if (m->m_role == Role::Host)
		return m->m_joined.size();
	if (m->m_role == Role::Client && m->m_cstate == Impl::CState::Joined)
		return 1 + m->m_remote.size();
	return 0;
}

const PeerInfo* Session::peer(PeerId id) const
{
	if (m->m_role == Role::Host)
	{
		auto it = m->m_joined.find(id);
		return it == m->m_joined.end() ? nullptr : &it->second->info;
	}
	if (m->m_role == Role::Client && m->m_cstate == Impl::CState::Joined)
	{
		if (id == kHostPeer)
			return &m->m_host_info;
		auto it = m->m_remote.find(id);
		return it == m->m_remote.end() ? nullptr : &it->second;
	}
	return nullptr;
}

void Session::on(Msg type, Handler h)
{
	const uint16_t t = static_cast<uint16_t>(type);
	if (t < static_cast<uint16_t>(Msg::GameBase))
	{
		m->logf("on(%s): core messages are handled by the session, handler ignored", msg_name(type));
		return;
	}
	if (h)
		m->m_handlers[t] = std::move(h);
	else
		m->m_handlers.erase(t);
}

void Session::clear_handlers()
{
	m->m_handlers.clear();
}

void Session::attach_local(LocalLink* link)
{
	m->m_local = link;
	if (link)
		link->set_epoch(m->m_epoch); // R1 1: its pushes are made in this world
}

LocalLink* Session::local() const
{
	return m->m_local;
}

std::vector<PeerInfo> Session::players() const
{
	std::vector<PeerInfo> out;
	if (m->m_role == Role::Host && m->m_local)
	{
		PeerInfo me;
		me.id = kHostPeer;
		me.state = PeerState::Joined;
		me.nick = m->m_cfg.nick;
		me.key = m->m_cfg.key;
		me.address = "local";
		me.local = true;
		me.plays = m->m_cfg.host_plays; // protocol 31
		out.push_back(std::move(me));
	}
	for_each_joined([&out](const PeerInfo& p) { out.push_back(p); });
	return out;
}

void Session::set_in_filter(InFilter filter) { m->m_in_filter = filter; }

void Session::send(PeerId to, Lane lane, Msg type, const Writer& payload)
{
	Impl& s = *m;
	try
	{
		if (s.m_role == Role::None)
			return;
		if (s.m_role == Role::Client && to != kHostPeer)
		{
			if (s.first_time(Impl::Once::ClientSendPeer))
				s.logf("send(%s): clients can only send to the host (peer 0), ignored", msg_name(type));
			return;
		}
		if (s.m_carrier && to == kHostPeer)
		{
			s.m_carrier->send(kHostPeer, lane, type, payload); // a carried host, as a client of its carrier's host
			return;
		}
		if (s.m_role == Role::Host && to == kHostPeer && s.m_local)
		{
			// the host player, over the link (it takes only what its gate admits), delivered at the next update
			if (payload.size() > kMaxPacketBytes)
			{
				s.logf("send(%s): payload of %zu bytes is too large, dropped", msg_name(type), payload.size());
				return;
			}
			s.m_local->push_to_client(type, lane, payload);
			return;
		}
		Conn* c = s.joined_conn(to);
		if (!c)
		{
			if (s.first_time(Impl::Once::NoPeerSend, to))
				s.logf("send(%s): peer %u is not joined, ignored", msg_name(type), unsigned(to));
			return;
		}
		if (payload.size() > kMaxPacketBytes)
		{
			s.logf("send(%s): payload of %zu bytes is too large, dropped", msg_name(type), payload.size());
			return;
		}
		if (!s.may_send(*c, type))
			return;
		s.send_packet(*c, lane, uint16_t(type), payload.ptr(), payload.size(), nullptr, 0, false);
	}
	catch (...)
	{
		s.logf("internal exception in send() was suppressed");
	}
}

void Session::broadcast(Lane lane, Msg type, const Writer& payload, PeerId except)
{
	Impl& s = *m;
	try
	{
		if (s.m_role == Role::Client)
		{
			if (except != kHostPeer)
				send(kHostPeer, lane, type, payload);
			return;
		}
		if (s.m_role != Role::Host)
			return;
		if (payload.size() > kMaxPacketBytes)
		{
			s.logf("broadcast(%s): payload of %zu bytes is too large, dropped", msg_name(type), payload.size());
			return;
		}
		{
			std::optional<net::Transport::Fanout> fanout;
			s.send_each(s.m_joined, except, lane, uint16_t(type), payload, fanout);
			if (s.m_part && !s.m_trunks.empty() && s.m_part->trunk_takes(type)) // a map server is a client of the world
				s.send_each(s.m_trunks, except, lane, uint16_t(type), payload, fanout);
		}
		if (s.m_local && except != kHostPeer)
			s.m_local->push_to_client(type, lane, payload); // the host player (the link's gate decides)
	}
	catch (...)
	{
		s.logf("internal exception in broadcast() was suppressed");
	}
}

void Session::kick(PeerId id, RejectReason reason, const std::string& text)
{
	Impl& s = *m;
	try
	{
		if (s.m_role != Role::Host)
			return;
		Conn* c = s.joined_conn(id);
		if (!c)
		{
			s.logf("kick: peer %u is not joined", unsigned(id));
			return;
		}
		s.kick_conn(*c, reason, text);
	}
	catch (...)
	{
		s.logf("internal exception in kick() was suppressed");
	}
}

uint32_t Session::send_blob(PeerId to, uint32_t kind, std::vector<uint8_t> data)
{
	Impl& s = *m;
	try
	{
		Conn* c = nullptr;
		if (s.m_role == Role::Host)
			c = s.joined_conn(to);
		else if (s.m_role == Role::Client && to == kHostPeer)
			c = s.joined_conn(kHostPeer);
		if (!c || c->carried)
		{
			s.logf("send_blob: peer %u is not joined, blob dropped", unsigned(to));
			return 0;
		}
		if (data.size() > kMaxBlobBytes)
		{
			s.logf("send_blob: %zu bytes exceed the %llu byte limit, blob dropped", data.size(),
				static_cast<unsigned long long>(kMaxBlobBytes));
			return 0;
		}
		s.cancel_blobs(*c, [kind](const OutBlob& old) { return old.kind == kind; }, "replaced by a newer blob");
		OutBlob b;
		b.id = s.m_next_blob_id++;
		if (!s.m_next_blob_id)
			s.m_next_blob_id = 1;
		b.kind = kind;
		b.epoch = s.m_epoch;
		b.crc = crc32(data.data(), data.size());
		b.data = std::move(data);
		const uint32_t id = b.id;
		s.logf("blob %u (kind %u, %zu bytes) queued for peer %u", unsigned(id), unsigned(kind), b.data.size(),
			unsigned(to));
		c->out_blobs.push_back(std::move(b));
		return id;
	}
	catch (...)
	{
		s.logf("internal exception in send_blob() was suppressed");
		return 0;
	}
}

void Session::accept_client_blob(uint32_t kind)
{
	m->m_client_blob_kinds.insert(kind);
}

void Session::limit_rate(Msg type, uint32_t burst, uint32_t refill_ms)
{
	const uint16_t t = static_cast<uint16_t>(type);
	if (!burst || !refill_ms)
	{
		m->m_rates.erase(t);
		return;
	}
	Impl::RateRule& rule = m->m_rates[t];
	rule.burst = burst;
	rule.refill_ms = refill_ms;
}

void Session::set_world_epoch(uint32_t epoch)
{
	Impl& s = *m;
	try
	{
		if (s.m_epoch == epoch)
			return;
		const uint32_t old = s.m_epoch;
		s.set_epoch(epoch); // R1 1: the LocalLink too
		if (s.m_role == Role::None)
			return;
		if (s.m_carrier)
		{
			// a carried host (a map server): the world's epoch is its carrier's, its peers are in it by definition
			s.m_carrier->set_world_epoch(epoch);
			for (auto& c : s.m_conns)
				c->epoch = epoch;
		}
		// Level-change review: a message that waited for the old world's return is void now (coop_world_gate.h)
		if (const size_t voided = s.m_held.purge(epoch))
			s.logf("%u waiting game message(s) made in world epoch %u are void: the world is epoch %u now", unsigned(voided),
				unsigned(old), unsigned(epoch));
		s.logf("world epoch %u (was %u)", unsigned(epoch), unsigned(old));
		// The world those blobs carry is gone: not a byte more of them.
		for (auto& c : s.m_conns)
			s.cancel_blobs(*c, [epoch](const OutBlob& b) { return b.epoch != epoch; }, "its world is gone");
		// Client: tell the host before anything made in the new world (the reliable lane keeps the order).
		if (s.m_role == Role::Client && s.m_cstate == Impl::CState::Joined && s.m_server)
		{
			Writer w;
			w.u32(epoch);
			s.send_core(*s.m_server, Msg::WorldEpoch, w);
		}
	}
	catch (...)
	{
		s.logf("internal exception in set_world_epoch() was suppressed");
	}
}

uint32_t Session::world_epoch() const
{
	return m->m_epoch;
}

void Session::set_world_gate(std::function<wgate::World()> gate)
{
	m->m_world_fn = std::move(gate);
}

void Session::set_world_gate_level(std::function<uint16_t()> level)
{
	m->m_world_level = std::move(level);
}

void Session::begin_world_join()
{
	m->m_online_set_fence.reset();
	m->m_held.void_client_holds();
}

bool Session::accept_online_set(uint32_t epoch, uint16_t level)
{
	return m->m_online_set_fence.accept(m->world_of() == wgate::World::Up, {epoch, level}, {m->m_epoch, m->world_level()});
}

wgate::HoldLosses Session::world_gate_losses(Msg type) const
{
	return m->m_held.losses(type);
}

Session::WorldGateStats Session::world_gate_stats() const
{
	WorldGateStats out;
	out.hold = m->m_held.stats();
	out.queued = m->m_held.size();
	out.queued_bytes = m->m_held.bytes();
	out.gaps = m->m_gaps;
	return out;
}

bool Session::send_operator_command(const std::string& line)
{
	Impl& s = *m;
	try
	{
		if (s.m_role != Role::Client || s.m_cstate != Impl::CState::Joined || !s.m_server)
			return false;
		OperatorCommandMsg msg;
		msg.line = line;
		Writer w;
		msg.write(w);
		s.send_core(*s.m_server, Msg::OperatorCommand, w);
		return true;
	}
	catch (...)
	{
		s.logf("internal exception in send_operator_command() was suppressed");
		return false;
	}
}

bool Session::self_host_rights() const
{
	return m->m_role == Role::Client && m->m_cstate == Impl::CState::Joined && m->m_self_host_rights;
}

void Session::send_chat(const std::string& text)
{
	Impl& s = *m;
	try
	{
		std::string t = text;
		utf8_truncate(t, kMaxChatBytes);
		if (s.m_role == Role::Host)
		{
			Writer w;
			w.u32(kHostPeer);
			w.str(t);
			for (const auto& kv : s.m_joined)
				s.send_core(*kv.second, Msg::Chat, w);
		}
		else if (s.m_role == Role::Client && s.m_cstate == Impl::CState::Joined && s.m_server)
		{
			Writer w;
			w.str(t);
			s.send_core(*s.m_server, Msg::Chat, w);
		}
	}
	catch (...)
	{
		s.logf("internal exception in send_chat() was suppressed");
	}
}

void Session::hold_connection(uint32_t ms)
{
	if (Session* world = m->m_carrier)
		world->hold_connection(ms);
	else
		m->m_tp.hold(ms);
}

void Session::seal_connection_hold()
{
	if (Session* world = m->m_carrier)
		world->seal_connection_hold();
	else
		m->m_tp.seal_hold();
}

uint64_t Session::keepalive_services() const
{
	return m->m_carrier ? m->m_carrier->keepalive_services() : m->m_tp.keepalive_services();
}

uint32_t Session::ms_since_host_heard() const
{
	if (m->m_carrier)
		return m->m_carrier->ms_since_host_heard();
	if (m->m_role != Role::Client || !m->m_server)
		return 0;
	const uint32_t ms = m->m_tp.ms_since_receive(m->m_server->peer);
	return ms == UINT32_MAX ? 0 : ms;
}

void Session::drop_silent_host()
{
	Impl& s = *m;
	try
	{
		if (s.m_carrier)
		{
			s.m_carrier->drop_silent_host();
			return;
		}
		if (s.m_role != Role::Client)
			return;
		// The game's own limit, not the transport's: the line says so, with how long the host has been silent.
		const uint32_t silent_ms = ms_since_host_heard();
		s.logf("client: the host has acknowledged nothing for %u ms: this game stops waiting for it (steady clock %llu ms)",
			unsigned(silent_ms), static_cast<unsigned long long>(steady_ms()));
		s.fail_client(connect_stage::lost_text(s.loss(false, silent_ms)));
		s.run_pending();
	}
	catch (...)
	{
		s.logf("internal exception in drop_silent_host() was suppressed");
	}
}

const std::string& Session::end_code() const
{
	return m->m_end_code;
}

void Session::set_log(LogFn fn)
{
	m->m_log = std::move(fn);
}

void Session::set_netsim(const NetSim& sim)
{
	m->m_sim = sim;
}

const NetSim& Session::netsim() const
{
	return m->m_sim;
}

std::vector<PeerTraffic> Session::peer_traffic() const
{
	std::vector<PeerId> ids;
	std::vector<net::PeerHandle> handles;
	const auto append = [&](PeerId id, const Conn* conn) {
		if (!conn || !conn->peer)
			return;
		ids.push_back(id);
		handles.push_back(conn->peer);
	};
	for (const auto& peer : m->m_joined)
		append(peer.first, peer.second);
	for (const auto& peer : m->m_trunks)
		append(peer.first, peer.second);
	if (m->m_role == Role::Client)
		append(kHostPeer, m->joined_conn(kHostPeer));
	const auto traffic = m->m_tp.traffic(handles);
	std::vector<PeerTraffic> out;
	out.reserve(traffic.size());
	for (size_t i = 0; i < traffic.size(); ++i)
	{
		const auto& bytes = traffic[i];
		out.push_back({ids[i], bytes.out_bytes, bytes.in_bytes, bytes.out_5s, bytes.in_5s});
	}
	return out;
}

const MsgStats& Session::stats(uint16_t type) const
{
	static const MsgStats zero;
	const auto it = m->m_stats.find(type);
	return it == m->m_stats.end() ? zero : it->second;
}

std::vector<uint16_t> Session::stats_types() const
{
	std::vector<uint16_t> out;
	for (const auto& kv : m->m_stats)
	{
		const MsgStats& s = kv.second;
		if (s.sent_count || s.recv_count)
			out.push_back(kv.first);
	}
	return out;
}

void Session::reset_stats()
{
	m->m_stats.clear();
}

// ============================================================================ free functions

PlayerKey generate_player_key()
{
	PlayerKey key{};
	if (!random_bytes(key.data(), key.size()))
	{
		// BCrypt failing is practically impossible; fall back to mixing time and addresses so the key is still unique.
		uint64_t a = random_u64() ^ steady_ms();
		uint64_t b = steady_ms() * 0xD6E8FEB86659FD93ull ^ reinterpret_cast<uintptr_t>(&key);
		std::memcpy(key.data(), &a, 8);
		std::memcpy(key.data() + 8, &b, 8);
	}
	return key;
}

uint32_t player_key_hash(const PlayerKey& key) { return fnv1a32(key.data(), key.size()); }

#ifdef _WIN32
bool sha256(const void* data, size_t size, Sha256& out)
{
	out.fill(0);
	BCRYPT_ALG_HANDLE alg = nullptr;
	if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
		return false;
	BCRYPT_HASH_HANDLE hash = nullptr;
	bool ok = BCRYPT_SUCCESS(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0));
	// BCryptHashData takes a non-const buffer: the input goes through a stack block, wiped after (it is a key).
	uint8_t block[64];
	const uint8_t* p = static_cast<const uint8_t*>(data);
	for (size_t left = size; ok && left > 0;)
	{
		const size_t n = std::min(left, sizeof(block));
		std::memcpy(block, p, n);
		ok = BCRYPT_SUCCESS(BCryptHashData(hash, block, ULONG(n), 0));
		p += n;
		left -= n;
	}
	SecureZeroMemory(block, sizeof(block));
	if (ok)
		ok = BCRYPT_SUCCESS(BCryptFinishHash(hash, out.data(), ULONG(out.size()), 0));
	if (hash)
		BCryptDestroyHash(hash);
	BCryptCloseAlgorithmProvider(alg, 0);
	if (!ok)
		out.fill(0);
	return ok;
}
#else
// SEC-01: the BCrypt version moved to platform/coop_platform_crypto.cpp (CommonCrypto CC_SHA256 on
// macOS). The contract is kept: any failure -> false with `out` zeroed (the caller reads an
// all-zero digest as "no digest"), and the stack block that carries the key copy is wiped.
bool sha256(const void* data, size_t size, Sha256& out) { return platform::sha256(data, size, out); }
#endif

namespace
{
bool is_blank(char c) { return c == ' ' || c == '\t' || c == '\r'; }

// Lowercase hex digit value, -1 for anything else.
int hex_digit(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}
} // namespace

std::string to_hex(const uint8_t* data, size_t size)
{
	static const char* digits = "0123456789abcdef";
	std::string s;
	s.reserve(size * 2);
	for (size_t i = 0; i < size; ++i)
	{
		s.push_back(digits[data[i] >> 4]);
		s.push_back(digits[data[i] & 15]);
	}
	return s;
}

bool key_digest_hex(const PlayerKey& key, std::string& out)
{
	Sha256 d;
	if (!sha256(key.data(), key.size(), d))
		return false;
	out = to_hex(d.data(), d.size());
	return true;
}

bool find_key_value(const std::string& ini, size_t& begin, size_t& len)
{
	bool in_coop = false;
	for (size_t pos = 0; pos < ini.size();)
	{
		size_t eol = ini.find('\n', pos);
		if (eol == std::string::npos)
			eol = ini.size();
		size_t a = pos, b = eol;
		pos = eol + 1;
		while (a < b && is_blank(ini[a]))
			++a;
		while (b > a && is_blank(ini[b - 1]))
			--b;
		if (a < b && ini[a] == '[')
		{
			in_coop = ini.compare(a, b - a, "[coop]") == 0;
			continue;
		}
		if (!in_coop || ini.compare(a, 3, "key") != 0)
			continue;
		size_t v = a + 3;
		while (v < b && is_blank(ini[v]))
			++v;
		if (v == b || ini[v] != '=')
			continue; // another name that starts with "key"
		++v;
		while (v < b && is_blank(ini[v]))
			++v;
		if (b - v != kPlayerKeyHexDigits && b - v != kKeyDigestHexDigits)
			return false;
		for (size_t i = v; i < b; ++i)
			if (hex_digit(ini[i]) < 0)
				return false;
		begin = v;
		len = b - v;
		return true;
	}
	return false;
}

bool key_from_hex(const std::string& hex, PlayerKey& out)
{
	out.fill(0);
	if (hex.size() != kPlayerKeyHexDigits)
		return false;
	PlayerKey key{};
	for (size_t i = 0; i < key.size(); ++i)
	{
		const int hi = hex_digit(hex[2 * i]), lo = hex_digit(hex[2 * i + 1]);
		if (hi < 0 || lo < 0)
			return false;
		key[i] = uint8_t((hi << 4) | lo);
	}
	out = key;
	return true;
}

bool migrate_key_value(std::string& ini)
{
	size_t at = 0, len = 0;
	if (!find_key_value(ini, at, len) || len != kPlayerKeyHexDigits)
		return false;
	PlayerKey key{};
	std::string digest;
	if (!key_from_hex(ini.substr(at, len), key) || !key_digest_hex(key, digest))
		return false;
	ini.replace(at, len, digest);
	return true;
}

// ============================================================================ JoinGate (R1 I4, R2 I4)

JoinGate::Verdict JoinGate::request(PeerId peer, uint64_t now_ms)
{
	Peer& p = m_peers[peer];
	if (p.in_flight || p.waiting)
		return Verdict::Refused;
	if (p.admitted_once && now_ms - p.last_admit_ms < kIntervalMs)
	{
		p.waiting = true;
		return Verdict::Later;
	}
	p.in_flight = true;
	p.admitted_once = true;
	p.last_admit_ms = now_ms;
	return Verdict::Admit;
}

std::vector<PeerId> JoinGate::due(uint64_t now_ms)
{
	std::vector<PeerId> out;
	for (auto& kv : m_peers)
	{
		Peer& p = kv.second;
		if (!p.waiting || now_ms - p.last_admit_ms < kIntervalMs)
			continue;
		p.waiting = false;
		p.in_flight = true;
		p.last_admit_ms = now_ms;
		out.push_back(kv.first);
	}
	return out;
}

bool JoinGate::loaded(PeerId peer)
{
	const auto it = m_peers.find(peer);
	if (it == m_peers.end() || !it->second.in_flight)
		return false;
	it->second.in_flight = false;
	return true;
}

void JoinGate::world_replaced()
{
	for (auto& kv : m_peers)
		kv.second.in_flight = kv.second.waiting = false;
}

void JoinGate::forget(PeerId peer)
{
	const auto it = m_peers.find(peer);
	if (it != m_peers.end())
		it->second.in_flight = it->second.waiting = false;
}

bool JoinGate::in_flight(PeerId peer) const
{
	const auto it = m_peers.find(peer);
	return it != m_peers.end() && it->second.in_flight;
}

bool JoinGate::waiting(PeerId peer) const
{
	const auto it = m_peers.find(peer);
	return it != m_peers.end() && it->second.waiting;
}

uint32_t crc32(const void* data, size_t size, uint32_t seed)
{
	const uint32_t* table = crc_table();
	const uint8_t* p = static_cast<const uint8_t*>(data);
	uint32_t c = ~seed;
	for (size_t i = 0; i < size; ++i)
		c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
	return ~c;
}
} // namespace coop
