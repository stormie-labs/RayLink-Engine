// Anomaly Coop — client requests and host arbitration.
//
// Only the host creates and destroys entities and changes who holds an item.
// A client asks; the host validates, applies the first valid request through the normal engine
// paths and replies ReqResult. The world change itself reaches everybody through the usual
// relays (EntitySpawn, EntityDestroy, EntityParent, EntityLocal), so the requester applies the
// same result as everybody else, with the same ids.
//
// Wire layouts (client -> host, ids in host numbering, every request starts with u32 seq):
//   ReqSpawn      u32 seq, u8 0xC6, u16 parent, vec3 pos, str section, varu n, n bytes item state (coop_items blob)
//                 u8 0xC7 adds u16 id, u16 source after parent - an item the client created already under an id
//                 the host leased it (IdLease / IdLeaseAck, xrCoop/coop_id_lease.h), source: the weapon a clone
//                 replaces (released by the host with the clone; the budget charges only what the clone costs more)
//                 The host builds the entity from its own section (it must have `class` and the lines its entity's
//                 constructor reads unchecked) and applies the item state with the ItemState checks; any other marker
//                 is refused (Malformed). Parser and class lines: xrCoop/coop_spawn.h.
//   ReqDestroy    u32 seq, u16 item
//   ReqUse        u32 seq, u16 item                       (eatables; effect already applied)
//   ReqTake       u32 seq, u16 item, u16 from, u16 to, vec3 pos, u8 flags
//   ReqDrop       u32 seq, u16 item, u16 from, u16 to, vec3 pos, u8 flags
//   ReqTransfer   u32 seq, u16 item, u16 from, u16 to, vec3 pos, u8 flags
//                 flags: 1 = already applied locally (thrown missile, launched rocket), 2 = trade, 4 = exact drop
//                 position (kMoveLocal, kMoveTrade, kMovePos); the host checks the reach whatever the flags say
//                 then optionally str riders (Drop / Transfer of a weapon leaving the client's character, at most
//                 riders::kMaxCarry bytes, xrCoop/coop_item_rider_rules.h): the text of the script bound to rider_carry,
//                 which the process that applies the move hands to the one bound to rider_carried before apply_move when the
//                 requester's character holds the item. A host without it reads up to the flags; a client without it
//                 sends none.
//   ReqHit        u32 seq, u16 target, vec3 shooter_pos, hit   (power etc. after the client's before-hit Lua)
//   ReqMoney      a change of the actor's money with a cause, not an amount: coop_money.h
//   ReqItemEvent  u32 seq, u16 item, u16 ge_type, u16 size, bytes after the GE header, u16 mechanic, u32 paid
//                 (ledger::UpgradePayment). GE_ADDON_DETACH: the bytes are str section, f32 condition (a silencer taken
//                 off; no payment). GE_INSTALL_UPGRADE: bought from `mechanic` (0xffff: a script's
//                 upgrade, refused unless scripted_upgrades) for `paid` RU the client's game charged. The host checks the
//                 mechanic (his talk lock, a live stalker with mechanic settings, within 6 m), the price
//                 (paid >= floor(cost x upgrade_min_percent)) and the balance, relays the upgrade, answers (always),
//                 then charges `paid` — the MoneyBalance follows the answer, also after a refusal of a paid one.
//                 A sold upgrade goes onto the host's game object and the others' copies (the owner's
//                 ItemState never adds one); a client whose upgrade was refused builds the item again from the
//                 host's entity (local destroy, StateDumpRequest).
//   ReqLaunch     u32 seq, u16 launcher, u16 rocket, vec3 pos, vec3 dir, vec3 vel, vec3 angular_vel
//                 the client already launched its copy (a visual that never detonates there); the host
//                 checks it, launches its own copy (it flies, detonates, is removed for everybody) and
//                 relays the launch to the other clients (EntityLocal op 2). Refused: the host removes the rocket.
// Host -> client:
//   ReqResult     u32 seq, u8 accepted, u8 reason, u16 subject
//   PlayerHit     u16 character, hit                     (damage for the receiver's own actor)
// hit = u16 who, u16 weapon, vec3 dir, f32 power, u16 bone, vec3 p_in_bone, f32 impulse,
//       u8 aim_bullet, u16 hit_type, f32 armor_piercing, u32 bullet_id
#pragma once

#include "xrCoop/coop_session.h"

class CSE_Abstract;
class CAI_Stalker;
class CActor;
class CWeaponMagazined;
struct SHit;
struct lua_State;

// Server option: players can hurt each other (default on). Console var for the lead.
extern int g_coop_friendly_fire;
// Client option (console coop_client_hit_perks, default on): before a hit of ours on a host creature goes
// out as ReqHit, the Lua before-hit chain runs here on the puppet (npc_on_before_hit / monster_on_before_hit with
// this player's belt and skills), and the resulting power, impulse, direction
// and type are sent; a handler that returns false drops the hit. The host runs its own chain as before (its Lua
// skips the host player's perks for a hit whose draftsman is another player's character) and still checks bounds.
extern int g_coop_client_hit_perks;

namespace coop
{
namespace requests
{
// True: a mirror handled the request; keep the silencer attached until its answer.
bool client_detach_silencer(CWeaponMagazined* weapon, const char* section);
// The host's move: this machine stayed in its world, whose epoch is `epoch` from now on. Before the session's own epoch moves.
void client_keeps_world(u32 epoch);

enum class Reason : u8
{
	Ok = 0,
	Malformed,
	NoProxy, // the peer has no character in this world
	Missing, // the object does not exist (any more)
	Moved, // the object is not where the client thinks: somebody else was first
	NotOwner, // not the requester's object / container of another player
	NotAllowed, // class or section a client may not create / touch
	BadSection,
	RateLimited,
	TooFar,
	Offline, // object or parent is offline on the host
	FriendlyFire,
	Engine, // the engine refused the change
	Queued, // not an answer: a leased create waits in the host's budget queue (accepted = false)
	Busy, // the host is loading a world: nothing happened
	Count
};
const char* reason_name(Reason r);

void init(); // once per process (sync::init): the spawn settings
void install_server(Session& s); // the world server's handlers (on the hosting session)
void install_client(Endpoint& e); // the client's (a remote client's session, the host player's LocalLink)
void reset();
void on_peer_left(PeerId id); // host: the player's spawn requests waiting for his budget go
void frame();
void print_status();
void register_console(); // coop_client_hit_perks (called from coop_presence::register_console)

// --- client: queue requests (any thread; sent from frame() on the main thread) ---
// Spawn the client game asked its own server for. Forwards its section and item state when the parent
// chain ends at our actor; otherwise it is the host's business and is dropped.
// Returns true if forwarded. `entity` stays owned by the caller.
bool client_forward_spawn(CSE_Abstract* entity);
void client_destroy(u16 local_item, bool use);
// The flags of client_move and of a move request on the wire.
constexpr u8 kMoveLocal = 1; // already applied on the client (thrown missile, launched rocket)
constexpr u8 kMoveTrade = 2; // a move of a trade
constexpr u8 kMovePos = 4; // the drop goes to `pos` exactly (drop at a chosen place, script teleport)
// Ownership change: from/to are local ids (0xffff = the world). Back-to-back reject + take of
// one item (box -> actor) merge into one transfer.
void client_move(u16 local_item, u16 from, u16 to, const Fvector* pos, u8 flags);
// Trusted host Lua transfers use the same checked delivery/rollback as remote requests.
// True means handled, including refusal; false outside the map-authority session.
bool host_transfer_item(u16 item, u16 from, u16 to);
int lua_bind_reserved_stash(lua_State* L);
int lua_drop_reserved_stash(lua_State* L);
// Updates the drop position of a queued move (GE_CHANGE_POS right after a drop). False if none.
bool client_move_position(u16 local_item, const Fvector& pos);
void client_hit(u16 local_target, const SHit& hit);
// Main thread: sends the queue now (as frame() does) and the queued money changes. Before a trade deal,
// so the host gets the item moves and money changes made before it first.
void client_flush_outbox();
void client_item_event(u16 local_item, u16 ge_type, const void* data, u32 size);
void client_player_died(u16 local_killer);
// GE_LAUNCH_ROCKET of our own launcher (router, any thread): reads the rocket's launch parameters and
// queues a ReqLaunch. False if the rocket has no game object here (nothing to send).
bool client_launch(u16 local_launcher, u16 local_rocket);

// --- Lua wrappers on a client (alife():create/create_ammo/clone_weapon/register/release) ---
// The request paths of the call gate (coop_callgate.h): alife_simulator_script.cpp asks the gate first and
// calls these on Request.
bool lua_client(); // true on a coop client in the host's world: the hooks below apply
bool lua_mirror(); // ... and his objects are copies: a map server runs the ALife calls of its Lua itself
// Returns nullptr after forwarding/refusing; for register=false returns a temporary object
// without an id that a later lua_register_spawn() forwards.
CSE_Abstract* lua_create(const char* section, const Fvector& pos, u32 level_vertex, u16 game_vertex, u16 parent,
    bool register_now, int ammo = -1);
CSE_Abstract* lua_clone(CSE_Abstract* source, const char* section, const Fvector& pos, u32 level_vertex,
    u16 game_vertex, u16 parent, bool register_now);
CSE_Abstract* lua_register_spawn(CSE_Abstract* object);
// alife():release on a client, the gate included: true = handled here (an own item released through the host, a
// refusal, a temporary object that was never created); false = the gate runs the stock code (an ltx override).
bool lua_release(CSE_Abstract* object);
// A personal zone with no parent (a map script's zone under a pin and a right click on the map, of a section it registered
// with coop.personal_section) is made on the client alone, under a leased id: true when a create of `section` with no parent
// is such a zone and can be made now. The call gate asks it as "own" of alife():create (alife_simulator_script.cpp), so the
// create reaches lua_create instead of a refusal; lua_create makes the zone, lua_release takes it out and keeps its id in the
// pool (xrCoop/coop_local_zones.h).
bool local_zone(const char* section);
// Lua: coop.personal_section(section) -> true when `section` is registered: its parentless creates on a client are that
// client's own (local_zone). A map script registers its sections on every machine at its game start. A raw C function for
// coop::script::register_raw (coop_script.cpp).
int lua_personal_section(lua_State* L);
// A refusal of the request path after the gate let the call through: counted, logged by the gate (name = a kCalls
// name such as "alife:register"). Returns nullptr.
CSE_Abstract* lua_refuse(const char* name, const char* why);

// --- leased ids (xrCoop/coop_id_lease.h) ---
// On a live client with a leased id, lua_create into our actor, lua_clone of our weapon and lua_register_spawn of a
// temporary object that holds an id create our item at once (registered, online in our inventory) and answer it; the
// host creates it with the same id (ReqSpawn 0xC7) or refuses, and the item is taken back here. A clone's source is
// released by the host with the clone: lua_release of it while the clone waits sends nothing.
// xrServer::entity_Destroy hook: true = `entity` is an item of ours the host refused, released just now; it stays
// allocated kQuarantineMs (a script may still hold its se_obj) and is freed later by this module. Any thread.
bool keep_released(CSE_Abstract* entity);
// Lua: coop.lease_ids() -> the leased ids this client can create its own items with now (0 elsewhere). A raw C function
// for coop::script::register_raw (coop_script.cpp); coop_mods_guard.script lets a weapon's scope swap through with one.
int lua_lease_ids(lua_State* L);
// Lua: coop.lease_waiting(id) -> true while item `id` (local numbering) waits for the host: its create under a leased id
// is not answered yet, or a clone of ours replaces it. A clone of it is refused then (nil);
// coop_mods_guard.script refuses the scope swap before the mod's own creates and tells the player.
int lua_lease_waiting(lua_State* L);
// Lua: coop.items.reach_through(box, through | nil) -> bool, on the process that decides (co-op: the host; server: the map
// server of the level). A player's reach to inventory box `box` is measured at object `through` (the furniture a mod keeps
// the box under and opens it from; xrCoop/coop_container_reach.h), or at the box again for nil: for his moves into and out of
// it and the removal of an item inside it (host_move, host_destroy). Ids in this process's numbering. False: not the decider
// here, no inventory box `box` here, no object `through` here or it is a player's character, a bad id. The caller checks
// first that the player is at `through`. Registered in coop.items (coop_initial_state.cpp items::register_lua).
int lua_reach_through(lua_State* L);
// True while item `id` (local numbering) waits for the host: the roster does not call it extra.
bool client_lease_waiting(u16 id);
// Replacement metadata is staged synchronously before registration on every process.
bool clone_export(u16 source, std::string& metadata, const char* stamp = nullptr);
bool clone_stage(u16 source, u16 target, const char* name, const std::string& metadata, int trust, const std::string& token);
bool clone_activate(u16 target);
bool clone_finish(u16 target, bool accepted);
bool prepare_local_clone(CSE_Abstract* source, CSE_Abstract* target);
bool before_clone_register(CSE_Abstract* target);
bool after_clone_register(u16 target, bool accepted);
bool cancel_unregistered_clone(CSE_Abstract* object);
bool write_clone_initial(Writer& w, CSE_Abstract* entity);
bool read_clone_initial(Reader& r, u16 target, std::vector<u8>& initial);
bool stage_clone_initial(CSE_Abstract* entity, const std::vector<u8>& initial, bool existing = false);
// A whole EntitySpawn message of another process (its 2-byte type first, then the layout of write_spawn, coop_entities.cpp): this
// copy of the entity it names takes the stamp of the magazined weapon it carries: coop_economy_mdata.script clone_take_stamp takes it
// while this copy has no stamp or the same one. Nothing else of the spawn is applied (not the whole adoption of a repeated
// spawn, client_on_spawn Known::Repeat -> stage_clone_initial, existing -> clone_adopt; the item's held and pending changes stay).
// `id_host`: the id it names (host numbering).
enum class SpawnStamp : u8
{
	NoWeapon, // another message, or a spawn with no weapon state in it (no magazined weapon)
	Malformed, // not read as write_spawn writes it
	NoEntity, // nothing under its id here, or a clone transaction of this process's own stands under it
	Refused, // not taken: this copy keeps another stamp, another item stands under the id (the name), a clone of it is in flight in
	         // Lua, or the snapshot or the Lua function is not there (clone_take_stamp)
	Taken,
};
SpawnStamp adopt_spawn_stamp(const u8* message, size_t size, u16& id_host);
// Our clone `id` of a weapon spawns in our actor in the slot its old weapon had (xrCoop/coop_clone_slot.h), while that
// slot is free. False: the engine's own default. CInventoryItem::net_Spawn (coop_equip.cpp on_item_spawn), main thread.
bool clone_spawn_slot(u16 id, u16& slot);
// Lua calls that would change the client's frozen ALife copy (teleport_object, kill_entity,
// set_switch_online/offline, set_interactive, the restrictions). A wrapper over the call gate: name is the kCalls name
// ("alife:kill_entity"), target the object id (0xffff = none; else it must exist in this world). runs_while_applying: a
// host command being applied runs it; false keeps the refusal then. true on a coop client = refuse (the gate counted and
// logged it).
bool lua_client_refuse(const char* name, u16 target = u16(-1), bool runs_while_applying = false);
// Host: `id` is online at a client: the stock ways of such an object need a game object the host does not have. The call
// is refused and counted, the object stays his. True = refused.
bool held_by_a_client(const char* name, u16 id);

// --- damage ---
// CAI_Stalker::Hit hook. true = do not apply here. Host: a player character never takes damage
// itself; hits of creatures and every explosion (whoever set it off) go to its player as
// PlayerHit (rules: xrCoop/coop_hits.h). Client: host-driven stalkers and avatars never take local damage.
bool stalker_hit(CAI_Stalker* npc, SHit* hit);
// Host side of the CActor::Hit hook (events::client_block_actor_hit). true = the host's player does not take this
// hit: another player's damage with friendly fire off. Its shots and blows are refused as ReqHit; its grenade, rocket
// or the barrel it shot explode here and hit the host's actor directly.
bool host_actor_hit_dropped(const CActor* actor, const SHit* hit);
// Host: detonates the free explosive `explosive` (a planted charge) as set off by `initiator`, a player's character or
// the host's actor: its blast and fragments are that player's, so friendly fire, kills and NPC blame count for them
// (stock CScriptGameObject::explode names the charge itself). False (nothing done) for a client, an
// explosive with a parent, or an initiator that is not an online player's character.
bool host_explode_as(u16 explosive, u16 initiator);
// Lua: coop.explode_as(explosive_id, initiator_id) -> bool, host numbering. A raw C function for
// coop::script::register_raw (coop_script.cpp); coop_npc_world.script calls it when present.
int lua_explode_as(lua_State* L);
// Client: damage for this machine's actor, authorised as a PlayerHit is (armour, artefacts, callbacks, HUD marks).
// What a host monster's ability does to us (coop_monster_fx.cpp), played here on the host's word.
void local_actor_hit(const SHit& hit, CObject* who, CObject* weapon);
} // namespace requests
} // namespace coop
