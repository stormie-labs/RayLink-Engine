// The wire layouts of the messages between the world server, the map servers and the players of the server mode (Msg
// 0x01D0-0x01DF; the journal of a map server, 0x01E0-0x01E1, is coop_journal_wire.h). One struct per message with write() and
// read(): read() takes nothing it cannot bound — a count over its limit, an id or an enum out of range, a float that is not
// finite or beyond any level, a string that is not a name, an id listed twice, a cut packet — and returns false with the
// message emptied; a message is read whole, and a packet with bytes left over is the caller's to refuse (read_all in the tests).
//
// A writer never turns a message that is over a limit into one that reads: the formats with a limit (LevelMap, LevelXferUp and
// Down, LevelBrain, Tunnel, LoadWait) have `bool fits() const` and `[[nodiscard]] bool write(Writer&) const`, which returns false
// and writes NOTHING (the Writer is as it was) for a message over a limit — a cargo of 32 KiB + 1, a ninth player, 256 squads,
// a packet of 65536 bytes. Cutting it down instead would deliver a partial Grant or a map without a player as a whole message.
// The caller sends such a message another way (a blob for a big cargo, two packets for the squads) or not at all. The fixed
// layouts have no limit to break and write() is void. A message within its limits is written and read back whole.
//
// Numbers of levels are game graph level ids (u16 on the wire, kNoLevel = none), players are session slots (PeerId < kMaxPeerSlots,
// the host is 0), objects are ids in the world server's numbering. The enums are numbered here; the logic that sends and handles
// them keeps its own types (coop_xfer.h, coop_levels_rules.h, coop_load_barrier.h) and converts at the engine's edge.
//
// Three formats carry the layout of an older message after a short header: LevelSnapshot (EntitySnapshot), LevelEntity (Entity*
// or ItemState) and the packet of a Tunnel. Their *Head structs read the header off the front of the Reader and leave the body
// to its own reader.
//
// Pure C++17, header-only, no engine dependencies: used by the engine and by the unit-test exe.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../coop_hash.h"
#include "../coop_checkpoint_base_rules.h" // Footing, the tail of LevelBodyFacts
#include "../coop_ids.h"
#include "../coop_levels_rules.h" // Gate: the byte of a LevelMap gate row
#include "../coop_protocol.h"
#include "../coop_wire.h"

namespace coop
{
namespace levels
{
namespace wire
{
using coop::kNoLevel; // a player still loading, an empty field
constexpr uint16_t kNoObject = kNoId; // the ids of the world server are u16
constexpr uint32_t kNoNode = 0xFFFFFFFFu; // no level vertex

// A full state of a level goes as a blob of this kind (LevelSnapshot with round > 0). Kind 1 is the world save
// (coop_join.h BlobWorldSave); 2 is left for the prepared save of a simultaneous load.
constexpr uint32_t kBlobLevelState = 3;

constexpr size_t kMaxMapPlayers = kMaxPeerSlots; // a row per player slot of the session (seat 0 and clients 1 .. 16)
constexpr size_t kMaxMapServers = 8; // the host's process and at most 7 map servers (coop_max_map_servers is 0..7)
constexpr size_t kMaxMapGates = 128; // levels with a gate in one table
constexpr size_t kMaxGateReason = 64; // a string id of the placard
constexpr size_t kMaxXferCargo = 32 * 1024; // what goes in one packet; a bigger cargo goes as a blob
constexpr size_t kMaxScripted = 64; // the scheme or section name of a squad
constexpr size_t kHashBuckets = 32; // LevelHash buckets, LevelResync mask bits
constexpr size_t kMaxTunnelPacket = 0xFFFF; // a u16 length
constexpr size_t kMaxBrainRows = 255; // squads, and assignments, in one LevelBrain (a u8 count each)
constexpr float kMaxCoord = 1.0e6f; // meters: beyond any level, finite

// The last gate a LevelMap row may carry: the Gate (coop_levels_rules.h: Free 0, BetterTogether 1, Together 2) is the enum of
// that byte. A Gate added there is added here.
constexpr uint8_t kLastGate = uint8_t(levels::Gate::Together);

// State of a server, shared by LevelMap and MapServerState.
enum class ServerState : uint8_t
{
	Loading = 0,
	Ready = 1,
	Draining = 2,
	Stopped = 3,
};
constexpr uint8_t kLastServerState = uint8_t(ServerState::Stopped);

namespace detail
{
inline bool finite_coord(float v)
{
	return std::isfinite(v) && std::fabs(v) <= kMaxCoord;
}

// A name the placard or a scheme uses: printable ASCII.
inline bool printable(const std::string& s, size_t max)
{
	if (s.size() > max)
		return false;
	for (const char ch : s)
	{
		const unsigned char c = static_cast<unsigned char>(ch);
		if (c < 0x20 || c > 0x7E)
			return false;
	}
	return true;
}

inline bool slot_ok(uint32_t peer)
{
	return peer < kMaxPeerSlots;
}

// Reads the `n` bytes left in `r` into `out` (the free tail of a message), at most `max`.
inline bool read_tail(Reader& r, std::vector<uint8_t>& out, size_t max)
{
	out.clear();
	const size_t left = r.remaining();
	if (!r.ok() || left > max)
		return false;
	out.resize(left);
	return left == 0 || r.bytes(out.data(), left);
}
} // namespace detail

// ---------------------------------------------------------------- LevelMap (0x01D0, world server -> players and map servers)

// Wire: u8 flags, u8 n, n x {u32 peer, u16 level, u8 in_world, u16 proxy, u32 money}, u8 m, m x {u16 level, u8 server, u8 state},
//       u8 g, g x {u16 level, u8 gate, str reason}.
// A player row says on which level a player stands or is on his way to (kNoLevel: on none), whether he finished loading it and
// which character he plays and what his balance is (a map server takes its virtual peers from these rows, and judges a trade by
// that balance: the book is the world server's). A server row says that a map server leads a level, and its state. A
// gate row is the world server's verdict on entering a level (the Gate of coop_levels_rules.h: 0 .. kLastGate) and the string id
// of the placard that says why; the game sends the levels whose gate is not open.
// Reserved: flag bit 2 and server kind 0. Nothing writes them; a map with either is refused.
struct LevelMapMsg
{
	enum Flags : uint8_t
	{
		Split = 1, // split levels are on
		Known = Split,
	};
	enum ServerKind : uint8_t
	{
		MapServerProcess = 1,
	};
	struct Player
	{
		uint32_t peer = 0;
		uint16_t level = kNoLevel;
		uint8_t in_world = 0;
		uint16_t proxy = kNoObject;
		uint32_t money = 0;
	};
	struct Server
	{
		uint16_t level = kNoLevel;
		uint8_t server = MapServerProcess;
		uint8_t state = uint8_t(ServerState::Ready);
	};
	struct Gate
	{
		uint16_t level = kNoLevel;
		uint8_t gate = 0;
		std::string reason;
	};

	uint8_t flags = 0;
	std::vector<Player> players;
	std::vector<Server> servers;
	std::vector<Gate> gates;

	// The three lists are within their limits (a player a row at the most, 8 servers, 128 gates).
	bool fits() const
	{
		return players.size() <= kMaxMapPlayers && servers.size() <= kMaxMapServers && gates.size() <= kMaxMapGates;
	}

	// False, nothing written, for a map over a limit.
	[[nodiscard]] bool write(Writer& w) const
	{
		if (!fits())
			return false;
		w.u8(flags);
		w.u8(uint8_t(players.size()));
		for (const Player& p : players)
		{
			w.u32(p.peer);
			w.u16(p.level);
			w.u8(p.in_world);
			w.u16(p.proxy);
			w.u32(p.money);
		}
		w.u8(uint8_t(servers.size()));
		for (const Server& sv : servers)
		{
			w.u16(sv.level);
			w.u8(sv.server);
			w.u8(sv.state);
		}
		w.u8(uint8_t(gates.size()));
		for (const Gate& g : gates)
		{
			w.u16(g.level);
			w.u8(g.gate);
			w.str(g.reason);
		}
		return true;
	}

	bool read(Reader& r)
	{
		*this = LevelMapMsg();
		LevelMapMsg tmp;
		tmp.flags = r.u8();
		const uint8_t n = r.u8();
		if (!r.ok() || (tmp.flags & ~uint8_t(Known)) != 0 || n > kMaxMapPlayers)
			return false;
		for (uint8_t i = 0; i < n; ++i)
		{
			Player p;
			p.peer = r.u32();
			p.level = r.u16();
			p.in_world = r.u8();
			p.proxy = r.u16();
			p.money = r.u32();
			if (!r.ok() || !detail::slot_ok(p.peer) || p.in_world > 1)
				return false;
			for (const Player& seen : tmp.players)
				if (seen.peer == p.peer)
					return false;
			tmp.players.push_back(p);
		}
		const uint8_t m = r.u8();
		if (!r.ok() || m > kMaxMapServers)
			return false;
		for (uint8_t i = 0; i < m; ++i)
		{
			Server s;
			s.level = r.u16();
			s.server = r.u8();
			s.state = r.u8();
			if (!r.ok() || s.level == kNoLevel || s.server != MapServerProcess || s.state > kLastServerState)
				return false;
			for (const Server& seen : tmp.servers)
				if (seen.level == s.level)
					return false;
			tmp.servers.push_back(s);
		}
		const uint8_t g = r.u8();
		if (!r.ok() || g > kMaxMapGates)
			return false;
		for (uint8_t i = 0; i < g; ++i)
		{
			Gate gate;
			gate.level = r.u16();
			gate.gate = r.u8();
			gate.reason = r.str();
			if (!r.ok() || gate.level == kNoLevel || gate.gate > kLastGate ||
			    !(gate.reason.empty() || char_name_valid(gate.reason, kMaxGateReason)))
				return false;
			for (const Gate& seen : tmp.gates)
				if (seen.level == gate.level)
					return false;
			tmp.gates.push_back(std::move(gate));
		}
		*this = std::move(tmp);
		return true;
	}
};

// ---------------------------------------------------------------- LevelMove (0x01D1, player -> world server)

// Wire: u32 seq, u8 kind, Exit: u16 changer; Trip: u16 graph, u32 node, vec3 pos, vec3 dir.
// A player leaves his level: through an exit (the level changer, its id in the world server's numbering) or on a trip (a
// guide's, a fast travel, a story ChangeLevel: the game vertex, the level vertex and the point of arrival). `seq` is answered
// by LevelMoveResult.
struct LevelMoveMsg
{
	enum Kind : uint8_t
	{
		Exit = 1,
		Trip = 2,
	};

	uint32_t seq = 0;
	uint8_t kind = Exit;
	uint16_t changer = kNoObject; // Exit
	uint16_t graph = kNoObject; // Trip: the game graph vertex
	uint32_t node = kNoNode; // Trip: the level vertex; kNoNode: the sender could not tell, a vertex of another level
	float pos[3] = {0.f, 0.f, 0.f}; // Trip
	float dir[3] = {0.f, 0.f, 0.f}; // Trip

	void write(Writer& w) const
	{
		w.u32(seq);
		w.u8(kind);
		if (kind == Exit)
			w.u16(changer);
		else
		{
			w.u16(graph);
			w.u32(node);
			w.vec3(pos);
			w.vec3(dir);
		}
	}

	bool read(Reader& r)
	{
		*this = LevelMoveMsg();
		LevelMoveMsg tmp;
		tmp.seq = r.u32();
		tmp.kind = r.u8();
		if (!r.ok() || (tmp.kind != Exit && tmp.kind != Trip))
			return false;
		if (tmp.kind == Exit)
		{
			tmp.changer = r.u16();
			if (!r.ok() || tmp.changer == kNoObject)
				return false;
		}
		else
		{
			tmp.graph = r.u16();
			tmp.node = r.u32();
			r.vec3(tmp.pos);
			r.vec3(tmp.dir);
			if (!r.ok() || tmp.graph == kNoObject)
				return false;
			for (int i = 0; i < 3; ++i)
				if (!detail::finite_coord(tmp.pos[i]) || !detail::finite_coord(tmp.dir[i]))
					return false;
		}
		*this = tmp;
		return true;
	}
};

// ---------------------------------------------------------------- LevelMoveResult (0x01D2, world server -> player)

// Wire: u32 seq, u8 verdict, u8 reason, u16 level.
// Go: the world server moves him now; Together: the level is entered together, he waits at its board; Refused: not now, and
// `reason` says why (Cap: the machine's limit of map servers, Gate: the level is closed to him, Invalid: not an exit he stands
// at). `level` is the level the answer is about. A verdict and its reason are one story: Go and Together have reason None,
// Refused always has one; read() refuses the other pairs.
struct LevelMoveResultMsg
{
	enum Verdict : uint8_t
	{
		Go = 0,
		Together = 1,
		Refused = 2,
	};
	enum Reason : uint8_t
	{
		None = 0,
		Cap = 1,
		Gate = 2,
		Invalid = 3,
	};

	uint32_t seq = 0;
	uint8_t verdict = Go;
	uint8_t reason = None;
	uint16_t level = kNoLevel;

	void write(Writer& w) const
	{
		w.u32(seq);
		w.u8(verdict);
		w.u8(reason);
		w.u16(level);
	}

	bool read(Reader& r)
	{
		seq = r.u32();
		verdict = r.u8();
		reason = r.u8();
		level = r.u16();
		if (!r.ok() || verdict > Refused || reason > Invalid || (verdict == Refused) != (reason != None))
		{
			*this = LevelMoveResultMsg();
			return false;
		}
		return true;
	}
};

// ---------------------------------------------------------------- LevelFlush (0x01D3, world server -> map server)

// Wire: u32 round, u8 why. Send the full state of your level (LevelSnapshot with this round), `why` is what it is for.
struct LevelFlushMsg
{
	enum Why : uint8_t
	{
		Save = 1,
		Move = 2,
		Stop = 3,
		HostMove = 4,
	};

	uint32_t round = 0;
	uint8_t why = Save;

	void write(Writer& w) const
	{
		w.u32(round);
		w.u8(why);
	}

	bool read(Reader& r)
	{
		round = r.u32();
		why = r.u8();
		if (!r.ok() || why < Save || why > HostMove)
		{
			*this = LevelFlushMsg();
			return false;
		}
		return true;
	}
};

// ---------------------------------------------------------------- LevelSnapshot (0x01D4), LevelEntity (0x01D5), map server -> world server

// LevelSnapshot wire: u16 level, u32 round, then the layout of EntitySnapshot. Round 0 is the stream; a round > 0 answers a
// LevelFlush and its full state goes as a blob of kind kBlobLevelState. Reads the header; the snapshot follows.
struct LevelSnapshotHead
{
	uint16_t level = kNoLevel;
	uint32_t round = 0;

	void write(Writer& w) const
	{
		w.u16(level);
		w.u32(round);
	}

	bool read(Reader& r)
	{
		level = r.u16();
		round = r.u32();
		if (!r.ok() || level == kNoLevel)
		{
			*this = LevelSnapshotHead();
			return false;
		}
		return true;
	}
};

// LevelEntity wire: u8 op, then the layout of the Entity* message or ItemState that the op names. Reads the op; the body follows.
// The ops are also those of a LevelJournal entry (coop_journal_wire.h): Destroy .. Logic but Report, and the journal's own ops
// after Logic (Joined .. FreshJoin). A LevelEntity carries Destroy .. Logic alone: read() refuses the
// journal's ops (they need the batch's order and its answer).
struct LevelEntityHead
{
	enum Op : uint8_t
	{
		Destroy = 0,
		Parent = 1,
		Died = 2,
		State = 3,
		Item = 4, // the wear its level gave loot (ground, a body, a box): the layout of ItemState State after its op byte (u16 item, str
		          // section, u8 flags 0, varu n, n bytes blob); the world server takes the condition alone (coop_levels_xfer.cpp client_loot)
		Spawn = 5, // an object it made under its ids: the layout of EntitySpawn
		Report = 6, // what it writes in the buckets LevelResync asked for: the layout of LevelReportBody
		Money = 7, // a deal of a player of its level: u32 peer, u64 delta (two's complement), u8 1 for a trade
		Tent = 8, // a tent or sleeping bag it put up for a player of its level, after its Spawn: u16 tent, u16 character
		Stash = 9, // the stash of a retiring player of its level (OpStash) is over, after the Parent of his things: u16 character, u8 1: things stay on him
		Logic = 10, // what the binder of a static object of its level would save: the layout of LevelLogicBody
		// LevelJournal only (coop_journal_wire.h has the bodies):
		Joined = 11, // a member joined a squad (register_member): journal::MemberBody
		Left = 12, // a member left a squad (unregister_member): journal::MemberBody
		Info = 13, // an info portion of a non-actor object given or taken by its writer: journal::InfoBody
		Ask = 14, // a release or an info the map server asks the world to execute on an object it does not write: journal::AskBody
		IdAsk = 15, // another block of ids, answered in the Ack: no body
		Carry = 16, // a part of the leaves of the modules' save_state the map server carries to the world save: journal::CarryBody
		Done = 17, // a numbered op ran here, with its answer: journal::DoneBody
		Flushed = 18, // the answer to LevelFlush: everything before it is in the journal: journal::FlushedBody
		FreshJoin = 19, // a virtual peer's join queue overflowed: journal::FreshJoinBody
	};

	uint8_t op = Destroy;

	void write(Writer& w) const { w.u8(op); }

	bool read(Reader& r)
	{
		op = r.u8();
		if (!r.ok() || op > Logic)
		{
			*this = LevelEntityHead();
			return false;
		}
		return true;
	}
};

// The tail of LevelEntity State: what the authority of a level sees of a player's body and the world server does not, he is no object
// there. `place` is checkpoints::sources::Place, `source` the object of that place.
// `footing` is the base whose ground he stands on by the map server's geometry, with its point (checkpoint::base::Footing: u8
// kind, u16 ref, 3 floats, u32 lv, u16 gv, always sent). Read as sent; whether it is sound (footing_ok) and names a base of the
// world is the world server's check. `partner`, right after `talking`, is the NPC of his talk lock there (dialog::host_lock_of)
// in the world server's numbering, kNoObject none. The world server keeps it only while he talks (kept_partner) and only for an
// object it has; Lua coop.levels.talk_partner(peer). Wire: u8 fight, u8 talking, u16 partner,
// u8 place, u16 source, the footing (21 bytes): 28 bytes.
struct LevelBodyFacts
{
	uint8_t fight = 0;
	uint8_t talking = 0; // he holds a talk lock there
	uint16_t partner = kNoObject; // the NPC of that lock
	uint8_t place = 0;
	uint16_t source = kNoObject;
	checkpoint::base::Footing footing;

	void write(Writer& w) const
	{
		w.u8(fight);
		w.u8(talking);
		w.u16(partner);
		w.u8(place);
		w.u16(source);
		w.u8(footing.kind);
		w.u16(footing.ref);
		w.vec3(footing.pos);
		w.u32(footing.lv);
		w.u16(footing.gv);
	}

	bool read(Reader& r)
	{
		LevelBodyFacts tmp;
		tmp.fight = r.u8();
		tmp.talking = r.u8();
		tmp.partner = r.u16();
		tmp.place = r.u8();
		tmp.source = r.u16();
		tmp.footing.kind = r.u8();
		tmp.footing.ref = r.u16();
		r.vec3(tmp.footing.pos);
		tmp.footing.lv = r.u32();
		tmp.footing.gv = r.u16();
		if (!r.ok())
		{
			*this = LevelBodyFacts();
			return false;
		}
		*this = tmp;
		return true;
	}
};

// What the world server keeps of a report's partner: the NPC while he talks, else nobody (a partner without a talk lock says nothing).
inline uint16_t kept_partner(const LevelBodyFacts& f) { return f.talking != 0 ? f.partner : kNoObject; }

// What the world server does with a body report (LevelEntity State) of a map server. Take: it places his character and keeps the
// facts. Crossed: the report crossed his move. A level move puts his seat and his character on the new level at once
// (on_level_move: host_player_moves, then the teleport), while the map server he left hears it only from the next LevelMap;
// a report it sent in between (every second, unreliable) names a body that is on another level now, or of a player who is
// between two levels. Dropping it is right (placing it would pull his character back to the level he left) and honest: no
// fault, no "!". The world's acceptance hands it here although its sender does not write him any more
// (accept::body_report_by_seat). Taken only from the map server that writes him (`sender_writes`): a report of the level of his
// seat from one that does not write him is no crossing. Refused: a fault of its sender - it does not read,
// the world has no such object, the object is online here, it is no player character, its vertex is not on its sender's
// level, its position is not a number, the sender has no level, or it reports his seat's level without writing him.
enum class BodyReport : uint8_t
{
	Take,
	Crossed,
	Refused,
};

inline BodyReport body_report_verdict(bool read, bool known, bool online_here, bool player_character, uint16_t body_level,
    uint16_t sender_level, uint16_t seat_level, bool position_valid, bool sender_writes)
{
	if (!read || !known || online_here || !player_character || sender_level == kNoLevel || body_level != sender_level ||
	    !position_valid)
		return BodyReport::Refused;
	if (seat_level != sender_level)
		return BodyReport::Crossed;
	return sender_writes ? BodyReport::Take : BodyReport::Refused;
}

// How long a map server may go on reporting a player whose seat left its level before it is its fault, not a crossing: the
// LevelMap that tells it goes out at once and at least every 5 s on the reliable lane (kMapEveryMs), so three of them. A map
// server that never lets him go (a missed leave: his character would stay online on the level he left) is still refused with "!".
constexpr uint64_t kBodyCrossedGraceMs = 15000;

// One run of crossed reports of a character: the sender's level, the level of his seat, since when, the last one when.
struct BodyCrossing
{
	uint16_t sender = kNoLevel;
	uint16_t seat = kNoLevel;
	uint64_t since = 0;
	uint64_t last = 0;
};

// A crossed report joins the run of its character and says how long that run has lasted (0 for its first). Another sender or
// seat, or a gap longer than the grace, starts a new run.
inline uint64_t body_crossing_age(BodyCrossing& c, uint16_t sender_level, uint16_t seat_level, uint64_t now)
{
	if (c.sender != sender_level || c.seat != seat_level || now < c.last || now - c.last > kBodyCrossedGraceMs)
		c = BodyCrossing{sender_level, seat_level, now, now};
	c.last = now;
	return now - c.since;
}

// A crossing is honest while its run is within the grace; a longer one is the sender's fault.
inline BodyReport body_crossing_verdict(uint64_t age) { return age <= kBodyCrossedGraceMs ? BodyReport::Crossed : BodyReport::Refused; }

// LevelEntity Report wire: u32 mask, u16 n, n x {u16 id, u32 gen} [, u32 round]. The Server audit code handles the round
// after the rows. The auditor compares the objects in those buckets and their generations with the ledger (coop_xfer.h audit).
struct LevelReportBody
{
	static constexpr size_t kMaxRows = 4096;
	struct Row
	{
		uint16_t id = kNoObject;
		uint32_t gen = 0;
	};
	uint32_t buckets = 0;
	std::vector<Row> rows;

	[[nodiscard]] bool write(Writer& w) const
	{
		if (rows.size() > kMaxRows)
			return false;
		w.u32(buckets);
		w.u16(uint16_t(rows.size()));
		for (const Row& row : rows)
		{
			w.u16(row.id);
			w.u32(row.gen);
		}
		return true;
	}

	bool read(Reader& r)
	{
		*this = LevelReportBody();
		LevelReportBody tmp;
		tmp.buckets = r.u32();
		const uint16_t n = r.u16();
		if (!r.ok() || n > kMaxRows)
			return false;
		tmp.rows.resize(n);
		for (Row& row : tmp.rows)
		{
			row.id = r.u16();
			row.gen = r.u32();
		}
		if (!r.ok())
			return false;
		*this = std::move(tmp);
		return true;
	}
};

// The body of LevelEntity Logic (xrCoop/coop_levels_logic.h). Wire: u16 id, u16 n, n bytes: the client_data of its entity, as
// CGameObject::net_Save writes it. Never empty: that would clear what the world server has.
struct LevelLogicBody
{
	static constexpr size_t kMaxBytes = 8 * 1024; // the stock's max_objects_size_in_save: an object of a save has 16 KiB with its spawn data
	uint16_t id = kNoObject;
	std::vector<uint8_t> bytes;

	bool fits() const { return id != kNoObject && !bytes.empty() && bytes.size() <= kMaxBytes; }

	[[nodiscard]] bool write(Writer& w) const
	{
		if (!fits())
			return false;
		w.u16(id);
		w.u16(uint16_t(bytes.size()));
		w.bytes(bytes.data(), bytes.size());
		return true;
	}

	bool read(Reader& r)
	{
		*this = LevelLogicBody();
		LevelLogicBody tmp;
		tmp.id = r.u16();
		const uint16_t n = r.u16();
		if (!r.ok() || n > kMaxBytes || n > r.remaining())
			return false;
		tmp.bytes.resize(n);
		if (n && !r.bytes(tmp.bytes.data(), n))
			return false;
		if (!tmp.fits())
			return false;
		*this = std::move(tmp);
		return true;
	}
};

// ---------------------------------------------------------------- LevelXferUp (0x01D6), LevelXferDown (0x01D7)

// Wire: u8 op, u16 id, u32 gen, then the cargo: the rest of the packet, at most kMaxXferCargo (a bigger one goes as a blob). The
// ops are the two halves of the two-phase transfer of coop_xfer.h (xfer::Op, one wire value for each op the core sends in that
// direction: levels_wire_xfer_ops_cover_the_core); which op carries a cargo is the logic's rule, not the wire's.
//   LevelXferUp   (the Holder, map server -> world server)  TakeReq, TakeCommit, ReleasePrepare, ReleaseCommit, SpawnPrepare,
//                                                            Destroy, AbortAck, Snapshot (the stream: cargo = seq + state)
//   LevelXferDown (the Ledger, world server -> map server)  Grant, Ack, Done, Abort, Drop, Snapshot (the ack of the stream and
//                                                            the auditor's resync request: cargo = seq)
// `id` is the root of the transferred unit in the world server's numbering, `gen` the generation of the transfer.
struct LevelXferUpMsg
{
	enum Op : uint8_t
	{
		TakeReq = 0,
		TakeCommit = 1,
		ReleasePrepare = 2,
		ReleaseCommit = 3,
		SpawnPrepare = 4,
		Destroy = 5,
		AbortAck = 6,
		Snapshot = 7,
	};

	uint8_t op = TakeReq;
	uint16_t id = kNoObject;
	uint32_t gen = 0;
	std::vector<uint8_t> cargo;

	// The cargo fits a packet (kMaxXferCargo); a bigger one goes as a blob.
	bool fits() const { return cargo.size() <= kMaxXferCargo; }

	// False, nothing written, for a cargo over the limit: a cargo cut to the limit would be applied as the whole object.
	[[nodiscard]] bool write(Writer& w) const
	{
		if (!fits())
			return false;
		w.u8(op);
		w.u16(id);
		w.u32(gen);
		if (!cargo.empty())
			w.bytes(cargo.data(), cargo.size());
		return true;
	}

	bool read(Reader& r)
	{
		op = r.u8();
		id = r.u16();
		gen = r.u32();
		if (!r.ok() || op > Snapshot || id == kNoObject || !detail::read_tail(r, cargo, kMaxXferCargo))
		{
			*this = LevelXferUpMsg();
			return false;
		}
		return true;
	}
};

struct LevelXferDownMsg
{
	enum Op : uint8_t
	{
		Grant = 0,
		Ack = 1,
		Done = 2,
		Abort = 3,
		Drop = 4,
		Snapshot = 5, // the ack of a snapshot stream (cargo: its sequence number) and the auditor's resync request
	};

	uint8_t op = Grant;
	uint16_t id = kNoObject;
	uint32_t gen = 0;
	std::vector<uint8_t> cargo; // Grant

	// The cargo fits a packet (kMaxXferCargo); a bigger one goes as a blob.
	bool fits() const { return cargo.size() <= kMaxXferCargo; }

	// False, nothing written, for a cargo over the limit: a cargo cut to the limit would be applied as the whole object.
	[[nodiscard]] bool write(Writer& w) const
	{
		if (!fits())
			return false;
		w.u8(op);
		w.u16(id);
		w.u32(gen);
		if (!cargo.empty())
			w.bytes(cargo.data(), cargo.size());
		return true;
	}

	bool read(Reader& r)
	{
		op = r.u8();
		id = r.u16();
		gen = r.u32();
		if (!r.ok() || op > Snapshot || id == kNoObject || !detail::read_tail(r, cargo, kMaxXferCargo))
		{
			*this = LevelXferDownMsg();
			return false;
		}
		return true;
	}
};

// ---------------------------------------------------------------- LevelBrain (0x01D8, world server -> map server)

// Wire: u8 s, s x {u16 squad, u16 assigned, u16 current, u8 action, u32 stay_ms, str scripted}, u8 a, a x {u16 squad, u16 smart,
// u16 old_smart}. The world's brain tells the squads that are online at the map server where to go (assigned smart, the smart
// they stand in, the action and how long to stay, the scripted scheme if any) and moves squads between smarts (old -> new).
struct LevelBrainMsg
{
	struct Squad
	{
		uint16_t squad = 0;
		uint16_t assigned = kNoId;
		uint16_t current = kNoId;
		uint8_t action = 0;
		uint32_t stay_ms = 0;
		std::string scripted;
	};
	struct Assign
	{
		uint16_t squad = 0;
		uint16_t smart = kNoId;
		uint16_t old_smart = kNoId;
	};

	std::vector<Squad> squads; // at most kMaxBrainRows
	std::vector<Assign> assigns; // at most kMaxBrainRows

	// At most kMaxBrainRows squads and as many assignments; the sender splits more over several packets.
	bool fits() const { return squads.size() <= kMaxBrainRows && assigns.size() <= kMaxBrainRows; }

	// False, nothing written, for more rows than that: the 256th squad would be one that is never told where to go.
	[[nodiscard]] bool write(Writer& w) const
	{
		if (!fits())
			return false;
		w.u8(uint8_t(squads.size()));
		for (const Squad& q : squads)
		{
			w.u16(q.squad);
			w.u16(q.assigned);
			w.u16(q.current);
			w.u8(q.action);
			w.u32(q.stay_ms);
			w.str(q.scripted);
		}
		w.u8(uint8_t(assigns.size()));
		for (const Assign& a : assigns)
		{
			w.u16(a.squad);
			w.u16(a.smart);
			w.u16(a.old_smart);
		}
		return true;
	}

	bool read(Reader& r)
	{
		*this = LevelBrainMsg();
		LevelBrainMsg tmp;
		const uint8_t s = r.u8();
		if (!r.ok())
			return false;
		for (uint8_t i = 0; i < s; ++i)
		{
			Squad q;
			q.squad = r.u16();
			q.assigned = r.u16();
			q.current = r.u16();
			q.action = r.u8();
			q.stay_ms = r.u32();
			q.scripted = r.str();
			if (!r.ok() || !detail::printable(q.scripted, kMaxScripted))
				return false;
			tmp.squads.push_back(std::move(q));
		}
		const uint8_t a = r.u8();
		if (!r.ok())
			return false;
		for (uint8_t i = 0; i < a; ++i)
		{
			Assign as;
			as.squad = r.u16();
			as.smart = r.u16();
			as.old_smart = r.u16();
			if (!r.ok())
				return false;
			tmp.assigns.push_back(as);
		}
		*this = std::move(tmp);
		return true;
	}
};

// ---------------------------------------------------------------- LevelHash (0x01D9), LevelResync (0x01DA)

// LevelHash wire: u16 level, u32 n, u64 set, 32 x u32. The auditor's view of a map server's objects: how many (n), a hash of the
// set of their ids, and a hash for each of 32 buckets of (id, gen, parent, alive) (coop_level_hash.h).
struct LevelHashMsg
{
	uint16_t level = kNoLevel;
	uint32_t n = 0;
	uint64_t set = 0;
	uint32_t bucket[kHashBuckets] = {};

	void write(Writer& w) const
	{
		w.u16(level);
		w.u32(n);
		w.u64(set);
		for (size_t i = 0; i < kHashBuckets; ++i)
			w.u32(bucket[i]);
	}

	bool read(Reader& r)
	{
		level = r.u16();
		n = r.u32();
		set = r.u64();
		for (size_t i = 0; i < kHashBuckets; ++i)
			bucket[i] = r.u32();
		if (!r.ok() || level == kNoLevel)
		{
			*this = LevelHashMsg();
			return false;
		}
		return true;
	}
};

// LevelResync wire: u8 mask[4] [, u32 round]. Send the full state of the buckets whose bit is set. Bucket i is bit
// (i % 8) of byte i / 8, or bit i of a little-endian u32. The Server audit code handles the round after the mask.
struct LevelResyncMsg
{
	uint32_t mask = 0;

	bool wants(size_t bucket) const { return bucket < kHashBuckets && ((mask >> bucket) & 1u) != 0; }

	void write(Writer& w) const
	{
		for (int i = 0; i < 4; ++i)
			w.u8(uint8_t(mask >> (8 * i)));
	}

	bool read(Reader& r)
	{
		mask = 0;
		for (int i = 0; i < 4; ++i)
			mask |= uint32_t(r.u8()) << (8 * i);
		if (!r.ok())
		{
			mask = 0;
			return false;
		}
		return true;
	}
};

// ---------------------------------------------------------------- Tunnel (0x01DB, host's process <-> map server)

// Wire: u32 peer, u8 flags, u16 len, packet[len]. The packet is a whole game message (its 2-byte type first) of a player of the
// map server's level: toward the map server it is what the player sent, toward the host's process what the map server sends to
// him (flag AllOnMap: to every player of the map, `peer` unused). `peer` is a session slot. Two flags say on which lane the host's
// process sends it on (neither: Reliable). A Tunnel carries a game message only: not a session message and not another
// Tunnel. The length is the rest of the packet.
struct TunnelMsg
{
	enum Flags : uint8_t
	{
		AllOnMap = 1,
		LaneUnreliable = 2,
		LaneBulk = 4,
		Known = AllOnMap | LaneUnreliable | LaneBulk,
	};

	uint32_t peer = 0;
	uint8_t flags = 0;
	std::vector<uint8_t> packet;

	// The type of the carried message (only after a read, or for a packet of at least two bytes).
	Msg type() const
	{
		return packet.size() >= 2 ? static_cast<Msg>(uint16_t(packet[0] | (packet[1] << 8))) : static_cast<Msg>(0);
	}

	// The packet is what a u16 length can name.
	bool fits() const { return packet.size() <= kMaxTunnelPacket; }

	// False, nothing written, for a longer packet: a packet cut to 65535 bytes would reach its handler as a whole message.
	[[nodiscard]] bool write(Writer& w) const { return write_raw(w, peer, flags, packet.data(), packet.size()); }

	// The bytes write() writes for a packet the caller holds elsewhere, without copying it into a TunnelMsg first.
	[[nodiscard]] static bool write_raw(Writer& w, uint32_t peer, uint8_t flags, const uint8_t* data, size_t size)
	{
		if (size > kMaxTunnelPacket)
			return false;
		w.u32(peer);
		w.u8(flags);
		w.u16(uint16_t(size));
		if (size != 0)
			w.bytes(data, size);
		return true;
	}

	bool read(Reader& r)
	{
		peer = r.u32();
		flags = r.u8();
		const uint16_t len = r.u16();
		packet.clear();
		// the peer is a session slot, unless the packet is for everybody on the map (then it is unused)
		const bool peer_ok = (flags & AllOnMap) != 0 || detail::slot_ok(peer);
		const bool one_lane = (flags & (LaneUnreliable | LaneBulk)) != (LaneUnreliable | LaneBulk);
		if (!r.ok() || (flags & ~uint8_t(Known)) != 0 || !one_lane || !peer_ok || len < 2 || r.remaining() != len)
		{
			*this = TunnelMsg();
			return false;
		}
		packet.resize(len);
		if (!r.bytes(packet.data(), len))
		{
			*this = TunnelMsg();
			return false;
		}
		const uint16_t inner = uint16_t(type());
		if (inner < uint16_t(Msg::GameBase) || inner == uint16_t(Msg::Tunnel))
		{
			*this = TunnelMsg();
			return false;
		}
		return true;
	}
};

// ---------------------------------------------------------------- the online byte of a spawn the trunk passes on

// EntitySpawn (write_spawn,
// coop_entities.cpp) is u16 id, u16 parent, u8 online, ...; the online byte says the entity is online where the sender has it. A
// player's machine brings a free entity that is in no level registry (a psy phantom: level.spawn_item with no game vertex) online
// at its spawn only when that flag speaks of the level he stands on (xrCoop/coop_mirror.h placement, flag_of_this_level): true of a
// co-op host, who stands on it. In the server mode every spawn comes from kHostPeer, the world server, which stands on no level of
// LevelMap; what the map server of his level sends him comes up the trunk in a Tunnel. The world server passes such an EntitySpawn
// on (coop_trunk.cpp trunk_host_on_tunnel, only to players of that level) with the byte kSpawnOnlineAtYourLevel: "online at the
// authority of the level you stand on". A reader takes any non-zero byte for online, as Reader::boolean always did; 2 also says
// whose flag it is. A co-op host writes 0 or 1, nothing else writes 2.
constexpr uint8_t kSpawnOnlineAtYourLevel = 2;
constexpr size_t kSpawnOnlineByte = 2 + 2 + 2; // in a carried packet (TunnelMsg::packet): its type, u16 id, u16 parent

// Marks a carried EntitySpawn that is online at its sender (the map server of the player's level). False, the packet as it was, for
// another message, an offline spawn, or a packet cut before its online byte.
inline bool mark_spawn_of_your_level(std::vector<uint8_t>& packet)
{
	if (packet.size() <= kSpawnOnlineByte || uint16_t(packet[0] | (packet[1] << 8)) != uint16_t(Msg::EntitySpawn) ||
	    packet[kSpawnOnlineByte] == 0)
		return false;
	packet[kSpawnOnlineByte] = kSpawnOnlineAtYourLevel;
	return true;
}

// ---------------------------------------------------------------- MapServerState (0x01DC), MapServerOrder (0x01DD)

// MapServerState wire: u8 state, u16 level, u32 frame_avg_ms, u32 frame_max_ms, u32 online, u32 mem_mb. What a map server tells
// the world server about itself: where it is in its life, the frame times of the last period, the objects it holds online, its
// private memory.
struct MapServerStateMsg
{
	uint8_t state = uint8_t(ServerState::Loading);
	uint16_t level = kNoLevel;
	uint32_t frame_avg_ms = 0;
	uint32_t frame_max_ms = 0;
	uint32_t online = 0;
	uint32_t mem_mb = 0;

	void write(Writer& w) const
	{
		w.u8(state);
		w.u16(level);
		w.u32(frame_avg_ms);
		w.u32(frame_max_ms);
		w.u32(online);
		w.u32(mem_mb);
	}

	bool read(Reader& r)
	{
		state = r.u8();
		level = r.u16();
		frame_avg_ms = r.u32();
		frame_max_ms = r.u32();
		online = r.u32();
		mem_mb = r.u32();
		if (!r.ok() || state > kLastServerState || level == kNoLevel)
		{
			*this = MapServerStateMsg();
			return false;
		}
		return true;
	}
};

// MapServerOrder wire: u8 order, u16 level. Serve the level; drain it (hand everything back, take no player); stop.
struct MapServerOrderMsg
{
	enum Order : uint8_t
	{
		Serve = 0,
		Drain = 1,
		Stop = 2,
	};

	uint8_t order = Serve;
	uint16_t level = kNoLevel;

	void write(Writer& w) const
	{
		w.u8(order);
		w.u16(level);
	}

	bool read(Reader& r)
	{
		order = r.u8();
		level = r.u16();
		if (!r.ok() || order > Stop || level == kNoLevel)
		{
			*this = MapServerOrderMsg();
			return false;
		}
		return true;
	}
};

// ---------------------------------------------------------------- LoadWait (0x01DE), LoadReady (0x01DF)

// LoadWait wire: u8 state, u32 epoch, u16 level, u8 reason, u8 n, n x {u32 peer, u8 ready}. The barrier of a simultaneous load, as the
// world server tells a player on his loading screen: Prepared (the world of this epoch is ready to be loaded: the save follows as a
// blob), Waiting (who is ready now), Enter (everybody is: leave the screen), Cancel (the load is off). `level` is the level
// of the epoch; `reason` says why a player loads: the group goes (Group). HostAlone and the states Away and Back are
// reserved: nobody sends them, a player takes them for nothing.
struct LoadWaitMsg
{
	enum State : uint8_t
	{
		Prepared = 0,
		Waiting = 1,
		Enter = 2,
		Cancel = 3,
		Away = 4,
		Back = 5,
	};
	enum Reason : uint8_t
	{
		Group = 0,
		HostAlone = 1,
	};
	struct Row
	{
		uint32_t peer = 0;
		uint8_t ready = 0;
	};

	uint8_t state = Prepared;
	uint32_t epoch = 0;
	uint16_t level = kNoLevel;
	std::vector<Row> rows;
	uint8_t reason = Group;

	// A row for each player of the session at the most.
	bool fits() const { return rows.size() <= kMaxPeerSlots; }

	// False, nothing written, for more rows: a player cut away would be taken for one nobody waits for.
	[[nodiscard]] bool write(Writer& w) const
	{
		if (!fits())
			return false;
		w.u8(state);
		w.u32(epoch);
		w.u16(level);
		w.u8(reason);
		w.u8(uint8_t(rows.size()));
		for (const Row& row : rows)
		{
			w.u32(row.peer);
			w.u8(row.ready);
		}
		return true;
	}

	bool read(Reader& r)
	{
		*this = LoadWaitMsg();
		LoadWaitMsg tmp;
		tmp.state = r.u8();
		tmp.epoch = r.u32();
		tmp.level = r.u16();
		tmp.reason = r.u8();
		const uint8_t n = r.u8();
		if (!r.ok() || tmp.state > Back || tmp.reason > HostAlone || n > kMaxPeerSlots)
			return false;
		for (uint8_t i = 0; i < n; ++i)
		{
			Row row;
			row.peer = r.u32();
			row.ready = r.u8();
			if (!r.ok() || !detail::slot_ok(row.peer) || row.ready > 1)
				return false;
			for (const Row& seen : tmp.rows)
				if (seen.peer == row.peer)
					return false;
			tmp.rows.push_back(row);
		}
		*this = std::move(tmp);
		return true;
	}
};

// LoadReady wire: u32 epoch. The player's loading screen of this epoch is up (and the world loaded under it).
struct LoadReadyMsg
{
	uint32_t epoch = 0;

	void write(Writer& w) const { w.u32(epoch); }

	bool read(Reader& r)
	{
		epoch = r.u32();
		if (!r.ok())
		{
			epoch = 0;
			return false;
		}
		return true;
	}
};
} // namespace wire
} // namespace levels
} // namespace coop
