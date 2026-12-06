// Anomaly Coop — world objects owned by the host (WP7): physics objects and doors, destroyables and
// breakables, anomaly zones and campfires, artefact activation, grenades, bolts and explosions
// (SPEC R-10.3, R-5.1, R-2.1, P1, P5, P6).
//
// Authority
//   Physics objects (CPhysicObject doors/crates/barrels, loose items, thrown projectiles, corpse ragdolls,
//   breakable pieces, destroyable fragments, cars): the host simulates. A client makes every such body
//   kinematic (each active element Fixed: no gravity, practically infinite mass) and places it from host
//   samples; at rest it keeps the host's final pose. A client "use" of a CPhysicObject and a body push are
//   requests to the host. Animated physic objects (gates) follow the host's animation phase instead.
//   Destroyables / breakables: hits reach the host (WP2 ReqHit); the host destroys or breaks; clients
//   replay the destruction visual and get the host's fragments as entities (WP2 EntityLocal).
//   Zones: the host runs the state machine; a client applies host states with the elapsed phase and never
//   switches on its own. Zone damage: on a client only to the local actor; on the host never to a player
//   character (the owner computes its own anomaly damage).
//   Grenades / bolts: a client sends a throw intent; the host spawns and throws the projectile (ALife entity,
//   replicated by coop_entities), flies it, detonates it. Explosions: only the host detonates; clients play
//   the host's explosion (exact position) as a visual without damage, or a fallback effect if the object is
//   missing. Damage to players comes from the host (WP2 PlayerHit).
//
// Wire (ids in host numbering; every payload starts with u8 kind):
//   EntityState host -> clients
//     1 Samples   (unreliable) u32 host_ms, u8 count, entries:
//                 u16 id, u8 flags (1 moving, 2 pose only), u8 n,
//                 pose only: vec3 pos, quat16; else n x { vec3 pos, quat16, lin16, ang16 }
//     2 Rest      (reliable)   u32 host_ms, u8 count, entries: u16 id, u32 section_hash, u8 n, n x { vec3, quat16 }
//     3 Anim      (reliable)   u8 count, entries: u16 id, u8 playing, f32 speed, f32 time
//     4 Destroyed (reliable)   u16 id, u16 bone, u16 hit_type, vec3 dir, f32 impulse, vec3 p_in_bone
//     5 Broken    (reliable)   u16 id
//     6 Explode   (reliable)   u16 id, u16 initiator, vec3 pos, vec3 normal, str section
//     7 Motion    (reliable)   u8 count, entries: u16 id, str cycle, u8 mix_in, u32 played_ms (a script's play_cycle on a
//                 free physic object: the live call, and the last of each object to a player who enters)
//   ZoneState host -> clients (reliable)
//     1 Zones     u16 count, entries: u16 id, u8 state, u32 elapsed_ms, u8 campfire (0 off, 1 on, 0xff n/a),
//                 f32 animator time (-1 if none)
//     2 Paths     u16 count, entries: u16 id, u32 section hash, vec3 origin, u16 i0, u8 i_step, u8 j_step, f32 x_mod,
//                 f32 z_mod, u32 phase_ms (F4 G11-2: the looping path of a moving zone, as the process that leads the map
//                 started it, with the time it has run; xrCoop/coop_loop_path_rules.h. Live, and to a player who comes later.
//                 The players put their copy of the zone on it: the zone they see is the zone that hurts them.)
//   EntityEvent client -> host (reliable)
//     1 Use       u16 object
//     2 Push      u16 object, u8 element, vec3 dir, f32 speed
//     3 Throw     u16 hand_item, vec3 pos, vec3 dir, vec3 velocity, u8 flags (1 consume, 2 can_take, 4 random spin)
//                 hand_item is in the character's inventory on the host; a grenade is always used up there, the
//                 consume flag only matters for a bolt (limited-bolts option of the thrower, R3 В7)
//     4 Activate  u16 artefact
//   quat16 = 4 x s16 (component * 32767); lin16/ang16 = 3 x s16 (value * 100).
//
// Threading: hooks may run in the game thread or the main thread; they only record facts under a lock.
// Sending and applying happen in frame() on the main thread.
//
// Included by many engine sources (hooks): keep it free of includes.
#pragma once

class CGameObject;
class CUsableScriptObject;
class CCustomZone;
class CMissile;
class CBlend;
class CSE_Abstract;
struct SHit;
struct SAnimParams;
struct lua_State;

namespace coop
{
class Session;
class Endpoint;
using PeerId = uint32_t; // same alias as xrCoop/coop_protocol.h

namespace objects
{
void install_server(Session& s); // F3a T4: the world server's handlers (on the hosting session)
void install_client(Endpoint& e); // F3a T4: the client's (a remote client's session, the host player's LocalLink)
void frame();
void reset();
void print_status();
// F4 G11-2: coop.loop_path_rule(section, rule) -> true | false, why: the script that moves the zones of a section registers
// their rule on every machine; coop.loop_path(zone_id, x, y, z, i0, i_step, j_step, x_mod, z_mod) -> bool: the process that
// leads its map starts the looping path of such a zone, and the engine runs it there and on the copies of every player of that
// map (ZoneState kind Paths). Called with the coop.* table (coop_script.cpp register_raw).
void register_lua(lua_State* L);

// Host: a client finished loading (JoinComplete). Pushes zone states and phases, the wander paths of moving zones, the rest
// poses of physics objects that moved since the level loaded, and the phases of animated physic objects (P5).
void host_on_peer_ready(PeerId id);

// Client: true if `obj` is a world physics object whose motion comes from the host here.
bool is_host_driven(const CGameObject* obj);

// ---------------------------------------------------------------- engine hooks
// Physics objects
void physic_anim(CGameObject* obj, CBlend* blend); // CPhysicObject::UpdateCL: animated door/gate phase
// CUsableScriptObject::use (hook requested from the lead): true = a client use of a physic object was sent
// to the host; the caller returns true without running the use callback.
bool client_intercept_use(CGameObject* obj, CGameObject* who);
// Client: the "Sleep" tip on a sleeping bag (its ph_idle logic runs on the host only); called by CActor's pick when the
// usable object it looks at has no tip.
void client_usable_tip(CUsableScriptObject* usable, CGameObject* obj);
// CScriptGameObject::play_cycle (live 2026-11-09, the X-16 levers; xrCoop/coop_motion_rules.h): the cycle a script plays on a
// free world physic object (ph_button: a lever's up / down) is the host's. Before the call: true = drop it (a client whose
// copy holds the host's word on that object). After a cycle was played: the host says it to the players of its world.
bool script_cycle_blocked(CGameObject* obj);
void on_script_cycle(CGameObject* obj, const char* anim, bool mix_in);
// CHelicopter::UpdateCL (hook requested from the lead): true = placed from host poses, skip own movement.
bool client_drive_pose(CGameObject* obj);

// Destroyables and breakables
bool world_hit_blocked(CGameObject* obj); // CDestroyablePhysicsObject::Hit: true = drop (client)
// CPHDestroyable::Destroy: true = do not spawn fragments here (client; the host's fragments arrive).
bool ph_destroy(CGameObject* obj, const SHit& fatal_hit);
// CPHDestroyable::NotificateDestroy: true = client, `part` is a fragment the host spawned.
bool fragment_from_host(CGameObject* source, CGameObject* part);
void on_break(CGameObject* obj); // CBreakableObject::Break
// CBreakableObject::SendDestroy, CExplosive::OnAfterExplosion: true = the host removes this object.
bool host_destroys(CGameObject* obj);

// Anomaly zones
// SwitchZoneState, GoEnabledState, GoDisabledState: true = a client must not switch on its own.
bool zone_switch_blocked(CCustomZone* zone);
// CCustomZone::OnStateSwitch: returns the time already spent in the new state (ms) to start from.
int on_zone_state(CCustomZone* zone, u8 new_state);
// CCustomZone::net_Spawn, at its end: the authority relays the state its zone starts in. CCustomZone::load takes it from
// the entity's client_data with no switch, and each machine has its own client_data (a client never saves), so a copy can
// start armed where the authority's zone is off, or the other way round. Elsewhere a no-op.
void on_zone_spawn(CCustomZone* zone);
// CCustomZone::OnStateSwitch, a client's Blowout applied `elapsed` ms after the host started it: the state clock to start
// at (its blast `blast_ms` when it is not long over, xrCoop/coop_hits.h zone_blowout_start).
u32 zone_blowout_start(u32 elapsed, u32 blast_ms);
// CCustomZone::UpdateBlowout, where it crosses m_dwBlowoutExplosionTime and AffectObjects runs: a client's state that came
// after this Blowout and is held behind it may be applied now (client_apply_zones). Elsewhere a no-op.
void zone_blast_passed(CCustomZone* zone);
// CCustomZone::CreateHit: true = drop (client: anything but the local actor; host: player characters).
bool zone_hit_blocked(CCustomZone* zone, u16 target_id);
// CAI_Stalker::feel_touch_on_contact, CCustomZone::shedule_Update (build 51: no anomaly woke for a client's character):
// true = `id` is a player's character on the authority of its level (a CAI_Stalker of section coop_player_avatar that
// is not parked). A zone feels it as it feels the actor (CActor::feel_touch_on_contact), whatever ai_die_in_anomaly
// and the NPC filters of mods say: the zone wakes and blows out for him, the hit itself is his own game's.
// No for a character that is not alive (g_Alive) and for a player who is down by the survival rules (survival::life_of).
bool zone_feels_player(u16 id);
// CBaseGraviZone::AffectPull / AffectPullAlife, CMincer telekinesis: true = do not push or grab `target_id`. The same test
// as zone_hit_blocked on the authority (a player's character, not the local actor): his own game pulls its own actor.
bool zone_pull_blocked(u16 target_id);
// CZoneCampfire::turn_on_script / turn_off_script: true = drop (client: the host decides).
bool campfire_turn_blocked(CGameObject* campfire, bool on);
// CTorridZone::UpdateWorkload (hook requested from the lead): step for the zone's path animator that keeps
// the client on the host's phase. `dt` in seconds.
float zone_anim_dt(CCustomZone* zone, const SAnimParams& anim, float dt);

// Artefacts
bool client_forward_artefact_activation(CGameObject* artefact); // CArtefact::ActivateArtefact

// Grenades, bolts, explosions
bool skip_fake_missile(CGameObject* missile); // CMissile::spawn_fake_missile: true on a client
void host_mark_projectile(CSE_Abstract* projectile); // spawn_fake_missile: host lets ALife take the thrown copy
void on_projectile_free(CGameObject* missile); // CMissile::OnH_B_Independent
bool client_throw(CMissile* missile); // CGrenade::Throw, CBolt::Throw: true = sent to the host
// R32 W7 follow-up (xrCoop/coop_throw_rules.h): false on a player's machine while the item's create is still pending
// (its lease is not confirmed): CMissile::Action does not start the throw, the item stays in hand.
bool throw_may_start(CMissile* missile);
// Addendum PJ3: before the authority writes a save, a thrown hand item its owner has not removed yet is removed now,
// so the save never keeps it (CALifeStorageManager::save).
void host_flush_consumes();
bool explode_blocked(CGameObject* explosive); // CExplosive::GenExplodeEvent: true on a client
void on_explode(CGameObject* explosive, u16 initiator, const Fvector& pos, const Fvector& normal); // CExplosive::OnEvent
bool explosion_visual_only(CGameObject* explosive); // CExplosive::Explode: no hits / blast here
} // namespace objects
} // namespace coop
