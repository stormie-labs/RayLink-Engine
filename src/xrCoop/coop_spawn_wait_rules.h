// Anomaly Coop: a spawn whose id a game object on its way out still holds waits for it; a stale copy in its way leaves.
// Why it waits: GE_DESTROY only marks a game object (CObject::setDestroy); it stays under its id until the destroy queue
// (CObjectList::ProcessDestroyQueue, at the end of the frame or before the next one's render). A client's own server can
// send GE_DESTROY and then M_SPAWN of one id in one pump (its entity went offline and online again), and the stock check in
// CGameObject::net_Spawn ("Object with ID already exists", any object under the id) refuses the spawn after half-making
// the new object; its soft fail (CLevel::g_sv_Spawn) runs the whole net_Destroy chain of that half-made object, which a
// stalker does not survive.
// Why a stale copy leaves: a game object of ANOTHER section under the id, not being destroyed, is a copy whose destroy never
// came: the level's server has no entity of it, its entity under the id is the spawn's now. Nothing else takes such a copy
// away. Kept, it holds the spawn back for good (the entity of the id never gets its object on this client) and stands
// without snapshots, taking no damage, until the client leaves the world.
// Why nothing is handed to an object on its way out: CObjectList sweeps the children of an object only when its destroy is
// registered (register_object_to_destroy), and no relcase clears a parent link. An object a dying holder takes after that
// (GE_OWNERSHIP_TAKE, GE_TRADE_BUY of the NEW entity of a reused id, run in the same pass as the spawn that met the old
// object) keeps a pointer to the freed holder after the destroy queue: its next update crashes.
// Rule: on a mirror a spawn reaches the stock net_Spawn only when no game object holds its id, and (for a held item) when
// its holder's object is not on its way out (else the item's GE_OWNERSHIP_TAKE goes to the dying holder). A stale copy under
// the spawn's id or under its holder's leaves this level after the spawn waited kEvictAfterFrames frames for it (a destroy
// of it that comes late still takes it the stock way), in the stock destroy order (eviction_plan): what it holds is
// destroyed, except a child whose entity lives on with the server under a holder that is not destroyed with it, which is
// only taken out (it would never be spawned again). The spawn then waits for the copy as for any object on its way out. A
// waiting M_SPAWN goes back into the level's event queue and runs again at a next frame, kMaxWaitFrames frames at most:
// then it is not made, logged (the stock net_Spawn would refuse it too, after half-making a game object). An event that
// hands an object to a game object on its way out, or to a stale copy waiting to leave, goes back into the queue in the same
// way (event_waits): at a next frame the id is the new object's. A holder change applied from the decider's word waits in the
// same way while the game object under the item's id or its new holder's is in the way (parent_step_end).
// The decision is the same in both modes (a co-op client's and a server player's level are both mirrors); single player and
// the host keep the stock code (mirror = false). Pure C++17, header-only, no engine types: coop_events.cpp
// (client_spawn_gate, client_evict_stale, client_hold_event, step_parent) and tests/test_spawn_wait_rules.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

#include "coop_object_identity.h"

namespace coop
{
namespace spawn_wait
{
// Frames a spawn may wait for its id. The destroy queue empties once a frame, so one is the rule; the rest is for an object
// that does not go when it should (a copy that did not leave, or that may not).
constexpr uint32_t kMaxWaitFrames = 30;
// Frames a spawn waits for a stale copy in its way before the copy is evicted. A destroy of the copy that still comes
// within them (none should: it was dropped for good, coop_object_identity.h) takes it the stock way; evicted at once, such a
// late destroy would reach the new object under the id. Each frame more is one more frame in which the new object is not
// made and the copy stands under its id.
constexpr uint32_t kEvictAfterFrames = 2;

// The level's game object under an id, judged against the entity the level's server has under that id: for the spawn's
// own id that is the spawn's entity, for its holder's id the holder's entity.
enum class Holder : uint8_t
{
	None,     // no game object under the id
	Leaving,  // a game object marked for destruction (GE_DESTROY came), still registered under the id
	SameKind, // a game object of the entity's section that stays: the object of this entity already
	OtherKind // a game object of another section that stays: a stale copy that outlived its entity
};

// present: Objects.net_Find(id) is not null; destroying: its getDestroy(); same_section: its section is the entity's (for
// the spawn's own id: the spawn's section; for a holder with no entity on the server: true, nothing to judge it by).
inline Holder holder_of(bool present, bool destroying, bool same_section)
{
	if (!present)
		return Holder::None;
	if (destroying)
		return Holder::Leaving;
	return same_section ? Holder::SameKind : Holder::OtherKind;
}

enum class Verdict : uint8_t
{
	Make,   // the stock path makes the game object now
	Wait,   // the whole M_SPAWN back into the level's event queue: decided again at a next frame
	Evict,  // a stale copy holds the spawn's id or its holder's and the spawn waited kEvictAfterFrames frames for it: it leaves
	        // this level now, and the M_SPAWN waits (as Wait)
	GiveUp, // waited kMaxWaitFrames frames: not made, logged
	Refuse  // the identity guard refuses it (coop_object_identity.h: Stale, OtherKind, Duplicate): not made, as before
};

// mirror: join::world_is_mirror(); guard: identity::spawn_verdict for this spawn, with live_same_kind = (self ==
// SameKind); self: what holds the spawn's id; holder: what holds the id of the spawn's holder (ID_Parent; None without
// one); evictable: a stale copy in the way may leave here (it is not the player's own character nor carries it);
// frames_waited: the frames this id waited already (WaitBook::waited).
inline Verdict decide(bool mirror, identity::Spawn guard, Holder self, Holder holder, bool evictable, uint32_t frames_waited)
{
	if (!mirror)
		return Verdict::Make; // the stock code, whatever the facts
	if (guard != identity::Spawn::Make)
		return Verdict::Refuse; // its entity is gone or of another kind, or its object is here already: waiting changes nothing
	// The stock net_Spawn refuses a spawn while ANY object holds the id: the leaving one goes at the frame's end, a stale one
	// only when it is taken away
	const bool stale = self == Holder::OtherKind || holder == Holder::OtherKind;
	const bool held = self != Holder::None || holder == Holder::Leaving;
	if (!stale && !held)
		return Verdict::Make;
	if (frames_waited >= kMaxWaitFrames)
		return Verdict::GiveUp;
	// a stale copy is evicted only after a short wait: a destroy of it that comes in the meantime takes it the stock way
	return stale && evictable && frames_waited >= kEvictAfterFrames ? Verdict::Evict : Verdict::Wait;
}

// One level-only step of an eviction: `id` is taken out of `holder` first when it has one (GE_OWNERSHIP_REJECT: just
// before its destroy, or an ordinary drop for one that stays), then destroyed (GE_DESTROY) unless it stays.
constexpr uint16_t kNoHolder = 0xFFFF;
struct EvictStep
{
	uint16_t holder = kNoHolder;
	uint16_t id = kNoHolder;
	bool destroy = true; // false: only taken out; it lies free on this level with all it holds
};

// (id, holder id) of every held game object of a level
using HeldList = std::vector<std::pair<uint16_t, uint16_t>>;
// (id, holder id on the level's server, kNoHolder: free) of each held game object whose entity the level's server has, of
// the object's section and online: an object that lives on there
using LiveList = std::vector<std::pair<uint16_t, uint16_t>>;

// The steps that take `copy` and all it holds out of the level, in the stock destroy order
// (xrServer::Process_event_destroy): each object after all it holds, the copy last (taken out of copy_holder when it has
// one). Each object once, also over a broken holder loop. A child that lives on (`live`) with a server holder that is not
// destroyed by this plan is only taken out, and what it holds stays in it: destroyed here, it would never be spawned again
// (its entity exists). One held by the copy's id there (the new entity of that id) or by a destroyed one is destroyed: it
// comes back with that holder. The copy is always destroyed.
inline std::vector<EvictStep> eviction_plan(uint16_t copy, uint16_t copy_holder, const HeldList& held,
    const LiveList& live = {})
{
	// breadth first from the copy: every holder comes before all it holds
	std::vector<EvictStep> order;
	order.push_back({copy_holder, copy});
	std::unordered_map<uint16_t, size_t> at{{copy, 0}};
	for (size_t i = 0; i < order.size(); ++i)
		for (const auto& h : held)
			if (h.second == order[i].id && at.emplace(h.first, order.size()).second)
				order.push_back({h.second, h.first});
	// what stays: a child that lives on with a server holder outside the destroyed part, and all under a staying one. Starting
	// from "all destroyed", a staying object can only make more stay (its own children, a child held by it there), so the
	// destroyed part shrinks until nothing changes.
	enum class Fate : uint8_t
	{
		Destroyed,
		TakenOut,
		Carried // under a holder that stays: not touched
	};
	const std::unordered_map<uint16_t, uint16_t> server_holder(live.begin(), live.end());
	std::vector<Fate> fate(order.size(), Fate::Destroyed);
	const auto destroyed = [&](uint16_t id) {
		const auto it = at.find(id);
		return it != at.end() && fate[it->second] == Fate::Destroyed;
	};
	for (bool changed = true; changed;)
	{
		changed = false;
		for (size_t i = 1; i < order.size(); ++i)
		{
			Fate f = Fate::Destroyed;
			if (!destroyed(order[i].holder))
				f = Fate::Carried;
			else if (const auto it = server_holder.find(order[i].id); it != server_holder.end() && !destroyed(it->second))
				f = Fate::TakenOut;
			if (f != fate[i])
			{
				fate[i] = f;
				changed = true;
			}
		}
	}
	std::vector<EvictStep> plan;
	for (size_t i = order.size(); i-- > 0;)
		if (fate[i] != Fate::Carried)
			plan.push_back({order[i].holder, order[i].id, fate[i] == Fate::Destroyed});
	return plan;
}

// What an event does to the game object it is addressed to (its dest)
enum class EventKind : uint8_t
{
	Other,    // anything that attaches nothing to it
	HandOver, // GE_OWNERSHIP_TAKE, GE_OWNERSHIP_TAKE_MP_FORCED, GE_TRADE_BUY: it becomes the holder of an object
	TakeOut   // GE_OWNERSHIP_REJECT, GE_TRADE_SELL: an object leaves it
};

// Whether an event of the level's queue goes back into the queue (decided again at a next frame) instead of running now.
// mirror: join::world_is_mirror(); dest: what holds the event's dest id on the level, judged against the server's entity
// under it (holder_of); evictable: a stale copy there may leave (it is not the player's own character nor carries it);
// held_now: a hand-over to that id went back into the queue in this frame already; frames_waited: the frames hand-overs to
// that id waited already (WaitBook::waited); object_coming: no game object holds the id while the level's server has its
// entity registered (an online entity: its M_SPAWN is in the level's queues, at the gate or in the prefetch queue).
// A hand-over to an object on its way out would leave a pointer to it in what it took; to a stale copy that waits to be
// evicted, it would go out with the copy. One held for such an object waits on while the new object of the id is still to
// come (SPAWN_ANTIFREEZE sends each re-queued spawn through the prefetch queue again, the events run first): run then, it
// would find no object and be dropped, and the item would stay where it was here while the server has it in its new holder.
// A later take-out for the same id follows the held hand-over so the two keep their order; with nothing held it runs (the
// stock destroy order takes things out before their holder's destroy). Bounded like a spawn: an object that does not go
// when it should, or does not come, gets the event the stock way.
inline bool event_waits(bool mirror, EventKind kind, Holder dest, bool evictable, bool held_now, uint32_t frames_waited,
    bool object_coming)
{
	if (!mirror || kind == EventKind::Other || frames_waited >= kMaxWaitFrames)
		return false;
	const bool in_way =
	    dest == Holder::Leaving || (dest == Holder::OtherKind && evictable) || (dest == Holder::None && object_coming);
	return in_way && (kind == EventKind::HandOver || held_now);
}

// What a holder change applied from the decider's word (coop_events.cpp step_parent) does about the game object under an id
// it names: the item's own, or its new holder's. The step gives the change to the level's server at once, which checks only
// that some game object not marked for destruction stands under each id (is_object_valid_on_svclient), and the level gets the
// hand-over through its event queue. A stale copy passes that check for the entity that has its id now: the server's item
// gets its new holder while the level's hand-over waits for the copy to leave (event_waits, bounded), or goes into the copy.
enum class StepEnd : uint8_t
{
	Go,     // the step goes on with what stands under the id (a live object of its entity, or none for an entity offline here)
	Wait,   // the step is tried again at a next frame, within its own retry budget: the object is on its way out, a stale copy
	        // waiting to be evicted, or the entity's own object is still to come
	Absent  // a stale copy stands for an entity that is offline here: no object of it comes, the step goes on as with none
};

// mirror: join::world_is_mirror(); here: holder_of for the id's game object against this machine's entity of the id;
// evictable: a stale copy there may leave (it is not the player's own character nor carries it); entity_online: that entity
// is online here (a non-ALife one counts as online), so its own game object is here or on its way.
// Going on while an online holder has no object here would take the holder for offline: the item would go offline and come
// online again at the holder, a destroy and a spawn of it every few frames until the holder's object came. The step waits
// for the item's own object in the same way.
inline StepEnd parent_step_end(bool mirror, Holder here, bool evictable, bool entity_online)
{
	if (!mirror)
		return StepEnd::Go;
	if (here == Holder::Leaving)
		return StepEnd::Wait; // it goes at the frame's end; what holds the id then decides
	if (here == Holder::SameKind || (here == Holder::OtherKind && !evictable))
		return StepEnd::Go; // the entity's own object, or a copy the gate never evicts either
	if (entity_online)
		return StepEnd::Wait; // a stale copy waiting to be evicted, or nothing yet: the entity's own object is on its way
	return here == Holder::OtherKind ? StepEnd::Absent : StepEnd::Go; // offline here: no object of it comes
}

// A wait whose spawn never came back (the stock pipeline dropped the requeued M_SPAWN: its ALife object went offline in
// between) is forgotten after this many frames: the next spawn of the id starts from zero.
constexpr uint32_t kForgetAfterFrames = 120;

// Frames each id has waited, counted once per frame however many spawns of the id wait in it (an online-offline-online
// flip in one pump queues two). Ids are the level's (local numbering); frames are Device.dwFrame.
class WaitBook
{
public:
	uint32_t waited(uint16_t id, uint32_t frame) const
	{
		const auto it = m_ids.find(id);
		if (it == m_ids.end() || frame - it->second.last_frame > kForgetAfterFrames)
			return 0u;
		return it->second.frames;
	}
	// `id` waits in `frame`
	void wait(uint16_t id, uint32_t frame)
	{
		Entry& e = m_ids[id];
		if (e.frames != 0 && frame - e.last_frame > kForgetAfterFrames)
			e.frames = 0; // an old wait that never came back
		if (e.frames != 0 && e.last_frame == frame)
			return;
		++e.frames;
		e.last_frame = frame;
	}
	// `id` waited in `frame` itself
	bool waits_in(uint16_t id, uint32_t frame) const
	{
		const auto it = m_ids.find(id);
		return it != m_ids.end() && it->second.frames != 0 && it->second.last_frame == frame;
	}
	// `id` was made, refused or given up: a later wait counts from zero
	void done(uint16_t id) { m_ids.erase(id); }
	void reset() { m_ids.clear(); }
	// ids with a wait on record (forgotten ones included until their id spawns again or the session resets)
	size_t size() const { return m_ids.size(); }

private:
	struct Entry
	{
		uint32_t frames = 0;
		uint32_t last_frame = 0;
	};
	std::unordered_map<uint16_t, Entry> m_ids;
};
} // namespace spawn_wait
} // namespace coop
