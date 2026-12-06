// Anomaly Coop — the world server applies what a map server reports, a map server says why it did not take a grant, and the journal's
// ops of coop_levels_xfer.cpp that the server's modes and scripts call. The rest of coop_levels_alife.cpp is declared in coop_levels.h.
#pragma once

#include "xrCoop/coop_protocol.h"
#include "xrCoop/srv/coop_grant_rules.h"
#include "xrCoop/srv/coop_journal_wire.h"
#include "xrCoop/srv/coop_levels_wire.h"

#include <cstdint>
#include <string>

class CSE_ALifeDynamicObject;

namespace coop
{
namespace levels
{
namespace logic
{
struct Kind;
} // namespace logic

// Classifies the entity for binder state that can stay with its level.
logic::Kind logic_kind(CSE_ALifeDynamicObject* e);

// coop_levels_xfer.cpp: a map server's numbered op ran here with `answer` (coop_main.encode of the executor's
// answer, scripts\coop_ops_done.script): a Done entry {origin, seq, answer} queued after the facts of the op's effect its hooks queued
// so far, so the frame's journal batch carries both (Lua srv.journal_done). False, nothing queued, on any other process, for a number or
// an answer journal::done::valid refuses, before this map server's holder of its world is made and once its hand-over is over.
bool journal_done(uint32_t origin, uint32_t seq, const std::string& answer);

// coop_levels_xfer.cpp: queue a map server's report of an incomplete join after earlier level facts. Main thread.
bool journal_fresh_join(PeerId peer, uint16_t level);

// coop_levels_xfer.cpp: the done-records this map server's replay raised reached its Lua (or it raised none); until then
// mapserver::server_frame does not say Ready. Main thread.
bool xfer_replay_heard();

// What became of one entry of a map server's journal:
//   Applied  the world took it (or had it already: a repeat changes nothing), or it is a body report that crossed the player's
//            move: a fact applied without effect (accept::BodyOutcome::Crossed), not counted as a take of the acceptance;
//   Ordered  reserved: the world passed it on as a far order to the map server that writes the object;
//   Refused  the acceptance (xrCoop/srv/coop_levels_accept.h) or the world's own rule refused it: `why` (journal::Why) goes back in
//            the journal's Ack, and the sender repairs towards the world.
enum class ApplyVerdict : uint8_t
{
	Applied,
	Ordered,
	Refused,
};

// The world server: one entry from the map server behind the bridge `author`, in the batch `epoch` (its seq; 0: no batch, every
// entry is before any fence). Every object fact goes through here: the acceptance first, then the one apply, whatever m_bOnline
// says; the broadcasts it makes skip that map's players (EchoOf). The journal's own ops that name no object (Carry, Done,
// Flushed, IdAsk) are the journal receiver's: Refused here. Money is applied here as before (a deal of a player of its map).
// Main thread, in a world server's session; Refused (why Refused) anywhere else.
ApplyVerdict host_apply_fact(PeerId author, const journal::Entry& e, uint8_t& why, uint32_t epoch = 0);

// The world server: an entry the audit's member heal makes in the name of the map server behind `author` (a Joined or a Left
// its report of a squad it holds implies; srv/coop_levels_xfer.cpp host_heal_member). The acceptance and the apply of host_apply_fact,
// but that map server never raised it, so its Holder adopted nobody at it: a Left takes the member home here (accept::leave_plan:
// heal; the map server's own Left is host_apply_fact's).
ApplyVerdict host_apply_heal(PeerId author, const journal::Entry& e, uint8_t& why, uint32_t epoch);

// The sender's fence for a root (its level move, a grant handed back): its journal's seq up to which the root is its. kNoFence
// (coop_writer_rules.h) when no fence stands for it; no fence is made yet, so it is always kNoFence.
uint32_t host_fence_of(PeerId author, uint16_t root);

// coop_levels_status: what the acceptance took and refused, by reason.
void host_accept_print_status();

// coop_levels_alife.cpp: why the last client_apply_state (coop_levels.h) of this map server did not apply its grant (Refusal::None
// when it did), and the member of a squad that kept the squad unbound (0xffff for any other refusal). Main thread.
grant::Refusal client_apply_refusal(uint16_t& member);
} // namespace levels
} // namespace coop
