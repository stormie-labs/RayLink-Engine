// Anomaly Coop — joining the host's world.
//
// Host: on JoinRequest it makes sure the player has a character (a proxy NPC in the host world,
// found by player key), writes a fresh save of the world and streams it to the client.
// A key the world has no character for chooses one first. The host answers its JoinRequest with Msg::CharOffer; the
// client shows it in the choice window (scripts\coop_menu_char.script, main menu) and sends Msg::CharChoice; the host's
// script checks it and picks the faction's start on the host's level (else a camp of the faction there, else next to the
// host); the host makes the character there with the faction's community, the script gives the kit and the money, and the
// world save follows as for a returning player. A refused choice is offered again with the reason; the time to choose
// is limited (xrCoop/coop_newchar.h). A player whose hardcore character retired goes the same way in the game
// (host_rejoin_peer); his new character does not count against coop_max_new_characters.
// Client: loads that save, so every server entity has the same id as on the host. Right after
// the save is read and before anything goes online, the client swaps roles: its local actor
// (id 0) takes the data of its own proxy, and the proxy takes the host actor's data — the proxy
// becomes the host's avatar on this machine. Then live sync starts.
//
// Files: coop_join.cpp (the host's join, the world's save and its transfer, the session's events and frame),
// coop_join_characters.cpp (a player's character: proxy, key, new and creator characters, the choice window),
// coop_join_transition.cpp (the waiting point of a level change and its Lua view), coop_join_transition_load.cpp (the
// simultaneous load of a group transition, the held loading screen, a player's own level move, seat holds),
// coop_join_swap.cpp (the client's role swap at load, the arrival journal); coop_join_impl.h is what they share.
#pragma once

#include "xrCoop/coop_ids.h"
#include "xrCoop/coop_session.h"

class CALifeObjectRegistry;
class CActor;
struct SHit;
struct GAME_NEWS_DATA;
class NET_Packet;
struct lua_State;

// Host setting (console coop_max_new_characters): how many new player characters (a player key the world has no character
// for) a session makes; default and range in xrCoop/coop_limits.h. Only keys that never had a character count; a key that
// had one in this session, or whose character retired in this world (hardcore), neither checks nor spends it.
extern int g_coop_max_new_characters;
// 1: print the C++ stacks of coop::diag. Off by default: dbghelp loads the ~225 MB PDB and stalls the game 1-2 min the
// first time, long enough for a client to freeze when its host crashed.
extern int g_coop_diag_stacks;
extern int g_coop_diag_fail_swap; // console coop_diag_fail_swap 1: the next load of this client ends as a world with no character for him

class CObject;
class CSE_ALifeSpaceRestrictor;
class CSE_ALifeLevelChanger;

namespace coop
{
// CGameObject::lua_game_object prints a C++ stack for the first kDestroyedObjectStacks accesses to a destroyed object after
// a player left a co-op session, not since the process started (single player and loads spent them, and every stack stalls
// the thread that prints it).
namespace diag
{
constexpr u32 kDestroyedObjectStacks = 3;
// A player left: the next kDestroyedObjectStacks accesses print a stack (armed again by every departure). Host:
// join::on_peer_left; client: another player left (Manager), or it left the host's world itself (on_session_lost).
void arm_destroyed_object_stacks();
// An access to a destroyed object: true if it is to print its C++ stack (takes one of the armed ones). Any thread.
bool take_destroyed_object_stack();
} // namespace diag

namespace join
{
// Blob kinds sent with Session::send_blob.
enum BlobKind : u32
{
	BlobWorldSave = 1,
	// The shared save of a group transition (the same layout as BlobWorldSave), sent with LoadWait Prepared to every
	// moving client before the host's own reload: everybody loads it at once (levels::wire kBlobLevelState is 3).
	BlobPreparedSave = 2,
};

// The decider's handlers (the joins, choices and votes of the players; the session's rate limits) and the client's
// (the decider's answers and its board), installed by each mode (Mode::install). A player's LevelMove (he leaves his level
// alone) is no handler of these: the server installs its own (srv/coop_srv_join.cpp), the co-op refuse_level_move.
void install_server(Session& s);
void install_client(Endpoint& e);
// A player's LevelMove where every level change is the group's: decoded and answered Refused (Invalid when unreadable).
void refuse_level_move(PeerId from, Reader& r);

// --- the Core's parts of the server's join (srv/coop_srv_join.cpp is made of them; nothing here asks a mode)
// The decider's handlers of a player's JoinRequest and WorldLoaded: the server's own handlers answer a map server's bridge, then call
// these for a player (as install_server installs them on every decider).
void player_join_request(PeerId from, Reader& r);
void player_world_loaded(PeerId from, Reader& r);
// A fresh save of the world served now under the file name `name`, read back, its files gone. False: it failed.
bool world_save(const char* name, std::vector<u8>& engine_part, std::vector<u8>& script_part);
// The world may be saved for a newcomer now: it is up with its actor, no group's load is handing out its saves, the level does not
// precache (a join waits for all of that).
bool world_save_ready();
// The save the last player held on his loading screen loaded (host_send_save: his map is led by another process, Mode::join_save, and
// that process is not up, Mode::level_ready): the process that comes up for his map loads the same world. Of the world served now and
// younger than five minutes; `engine` and `script` nullptr when there is none. Main thread, valid until the next frame.
struct HeldSave
{
	u64 at = 0; // mgr().now_ms() when it was written
	const std::vector<u8>* engine = nullptr;
	const std::vector<u8>* script = nullptr;
};
HeldSave held_save();
// AvatarList: who plays each character of the world, to everybody (the decider makes it, a map server takes it).
void host_send_owners();
// A move of the group is under way: its simultaneous load, or the go of its waiting point (nobody else leaves meanwhile).
bool group_moves();
// The body of player `id` in the world served now; nullptr when he is not in it (the host player's is this process's actor).
CObject* player_body_here(PeerId id);
// Metres from `p` to the nearest shape of `restrictor` (a level exit is one).
float exit_distance(const CSE_ALifeSpaceRestrictor& restrictor, const Fvector& p);
// The enabled level exit `id` of the level this process has loaded; nullptr when it is none.
CSE_ALifeLevelChanger* exit_here(u16 id);

// --- host ---
bool host_can_start(); // in a level with ALife and a living actor
void on_host_started();
u64 host_session_serial();
void on_peer_left(PeerId id); // parks the player's proxy and takes it out of the world

// Proxy (avatar) of a peer in the host world, kNoId if none. Host only.
u16 proxy_of_peer(PeerId id);
u64 join_generation(PeerId id); // World decider: serial of the live join, or 0 while absent or loading.
PeerId peer_of_proxy(u16 proxy_id);
// The player of proxy `id` is connected and has finished loading the world (WorldLoaded). Only then is
// his character in the world: an absent or still loading player's proxy stays offline (coop::switch_vote).
bool host_player_in_world(u16 proxy_id);

// Host: a player's character of this world, also of a player who left (it lives on in the save). `peer` is kInvalidPeer
// when its player is not connected, in_world as host_player_in_world.
struct Member
{
	u16 id = kNoId;
	PeerId peer = kInvalidPeer;
	bool in_world = false;
};
// The characters still in play, the host's actor not among them: a retired one or one out of a hardcore run is not.
std::vector<Member> host_members();

// Host: increments when a load or level change replaces the served world (on_world_created), and so does the
// session's world epoch: the session drops what peers made in an older world. Requests from peers that
// rejoin the current world but have not loaded it yet must be ignored (see sync::host_peer_joining).
u32 host_world_epoch();
// Engine hook (end of the CALifeSimulator constructor, main thread): a world was created
// (save loaded, level changed, new game). A same-level quick load deletes and recreates the
// simulator in one call, often at the same address, so the pointer cannot tell worlds apart.
void on_world_created();
// Number of worlds created in this process (any role).
u32 world_generation();
// level.disable_input / enable_input may run under the co-op loading screen.
void set_script_input_disabled(bool off);
// Host: move the group at once through the exit somebody waits at (console coop_accept_transition, the chat's /go),
// whoever is missing. The level change is built from the host's own level changer.
bool accept_transition();

// --- the waiting point of a level change (rule and messages in xrCoop/coop_transition.h) ---
// Where the group travels together it changes level together: a player who stands in the zone of an exit (or in a
// route restrictor that leads into it, coop.transition_route) is ready for it, one who is not at the exit may hold a key to
// come along from where he is, the group goes on the moment every player in the world is ready (no countdown; the screens
// darken, the load follows a second later). Both roles run
// it from frame(); the placard reads coop.transition() (scripts\coop_hud_transition.script). The host player votes
// and reads the board over the local link like a client (TransitionVote / TransitionState); the group's move is one
// simultaneous load (LoadWait / LoadReady: every client in the world loads the transition's save with the host, the loading
// screens come off together, hold_loading_screen below).
// Hook of CLevelChanger (the stock "go?" dialog and the silent change of its zone): true = the group waits here, the
// stock reaction stays off. False for a disabled exit (its own message stays), outside a session and for a host nobody
// has joined. `next_vertex` (where it leads) is not read: the stock hook passes it.
bool transition_owns_exit(bool exit_enabled, u16 next_vertex);
// A host alone in his session: the exit takes him at once, the stock "go?" dialog stays off too. False for a
// disabled exit (its own message stays) and outside a session.
bool exit_without_dialog(bool exit_enabled, u16 next_vertex);
// Hook of game_sv_Single::change_level, the one place every level change of the host goes through (the zone, the
// dialog, jump_to_level of a guide): true = held, the group waits (a guide trip, which has no exit, needs everybody's
// yes); false = the stock change goes on (no players besides the host, or the board's own change). `P` is read, not
// consumed.
bool host_gate_level_change(NET_Packet& P);
// A local route, group vote or outstanding map move already owns the next load.
bool transition_busy();
// Console coop_transition_consent (any player who is NOT at the exit the board waits at): the key held: he goes
// with the group from where he is (no distance) until he holds it again. coop_transition_cancel (any player): the key held
// while ready: withdraw (at an exit: no claim until he leaves the zone; coming along: not any more); a guide trip: not
// confirmed. coop_transition_confirm (client): yes to the host's guide trip. The host's "go now" key is gone (the chat's
// /go, accept_transition, stays).
bool transition_consent();
bool transition_cancel();
bool transition_confirm();
// coop.transition() and coop.transition_route() for Lua (coop_script.cpp register_raw).
void register_lua(lua_State* L);
// Host: player `peer` goes through the join again in the world the host serves now: SessionReset {why,
// epoch} to him alone, with the epoch he is in already (his session and the host's take it as it is), his entry
// loading, his world traffic held (sync::host_begin_join), his character nobody's. His JoinRequest finds his character
// by key, or with none (a retired hardcore character) offers him a new one. A join of his still in flight
// is void; the 5 s between two admissions hold (a JoinRequest within them waits, JoinGate::Later, and goes after).
// False if he is not a player of this session in the world (no entry, the host itself).
bool host_rejoin_peer(PeerId peer, const char* why);
// The decider of the world: the character `proxy` a level change moves turns to the angles of its point of arrival, as the
// stock level change turns the actor (arrival::facing): a teleport moves only the place, and the player's actor takes its
// view from the character in the role swap.
void face_arrival(u16 proxy, const Fvector& angles);
// SessionReset reason for a player whose hardcore character is retired. In client_on_session_reset (coop_join.cpp),
// this reason gives the player a different character in the same world and carries over no state. Every other
// SessionReset with the client's current epoch brings back the same character with its state.
constexpr const char* kRejoinNewCharacter = "new character";
// Host: the map server of `level` is gone: every player there loads anew (`why`: a string id, shown to him): on the same level when
// a new one is coming, on the host's when none can (levels::host_player_loads).
void host_rejoin_level(u16 level, const char* why);
// Host: the character of player key `key_digest` retired. Kept for this session and in the
// world (the host actor's custom data, [coop_retired], death::note_retired_key: the newest 64): his new character, now
// or in a later session, neither checks nor spends coop_max_new_characters, and starts with nothing -
// no kit, no faction money, the offer has 0 points - unless coop_hardcore_new_kit is on (death::host_new_kit).
void host_key_retired(const std::string& key_digest);

// --- a map server: the players of its level, as the world server's LevelMap names them
// He is on his way here: his character is his, his world traffic waits.
void server_player_came(PeerId peer, u16 proxy);
// He finished loading: his character comes online, he gets what is online here.
void server_player_in_world(PeerId peer);

// --- where a player's join ended (the host, a map server): the guard of his arrival (xrCoop/coop_arrival.h Guard)
// True while hits on his character are dropped: from his WorldLoaded until his game runs, he acts, or the guard's limit.
bool arrival_guarded(PeerId peer);
// He hit something: his guard ends.
void arrival_acted(PeerId peer);

// --- client ---
// Client touched a level exit: the host decides. Only the id of the level changer goes to the host.
void client_request_level_change(NET_Packet& P);
void on_welcome(const WelcomeMsg& w);
// Server entity id that represents this client in the host world (our own proxy there).
// On the client the ids 0 and my_proxy() are swapped against the host numbering.
u16 my_proxy();

// Host id <-> local id. Identity for every id except the swapped pair (0, my_proxy()).
inline u16 to_local(u16 host_id)
{
	const u16 p = my_proxy();
	if (p == kNoId)
		return host_id;
	return host_id == 0 ? p : (host_id == p ? 0 : host_id);
}
// public API: Wire writers name the direction of the symmetric ID mapping.
inline u16 to_host(u16 local_id) { return to_local(local_id); } // swap is symmetric

// --- both ---
void on_session_lost(const char* reason);
void on_blob_progress(PeerId from, u32 id, u32 kind, u64 done, u64 total);
void on_blob_complete(PeerId from, u32 id, u32 kind, std::vector<u8>& data);
void frame();
void print_status();

// --- engine hooks ---
// Client: ALife read the objects of the save but has not registered them yet (no children
// lists, nothing online). Applies the role swap by rewriting ID_Parent.
void on_alife_objects_loaded(CALifeObjectRegistry& objects);
// Client, after ALife registered them (the new level's graph is loaded, the actor has not spawned): a character the host
// put on the new level blind goes on its ground (xrCoop/coop_arrival.h).
void on_alife_registered();
// The journal of this player's transition: a health the co-op code set, a hit on the own actor (blocked:
// dropped by co-op). No-ops when no transition is being watched.
void arrival_apply(const char* what, float from, float to);
void arrival_hit(const CActor* actor, const SHit* hit, bool blocked);
// True while a coop client is loading the host's world.
bool client_loading_world();
// A client's PDA log is his own, not the one the host's save brings (xrCoop/coop_news_log.h).
void client_news_added(const GAME_NEWS_DATA& news);
void client_take_news_log(xr_vector<GAME_NEWS_DATA>& actor_log);
// Received world snapshots are a private load cache, never a campaign save or quick-load target.
bool is_client_cache_save(LPCSTR name);
void client_cache_path(string_path& out, LPCSTR extension);
void prepare_client_cache(); // once at engine initialization; preserves legacy files in an archive
bool may_save_world(); // blocks client writes, including a mirror while disconnect tears it down
// This machine's world is a mirror of a host's: loaded from the host's save as a co-op client (also while it loads).
// It stays so after the session ends (the client leaves the session before the level is torn down, SLS_Clear runs with
// the phase Off), until another world (a load, a level change, a new game) replaces it or this machine hosts it. Any
// thread.
bool world_is_mirror();
} // namespace join

// Engine hook (CGamePersistent::game_loaded): the loading screen of a simultaneous group load stays up. A player
// whose world of the transition is loaded waits on it until the world server says Enter (every mover is ready, or a minute
// after the server's world came up), then all screens come off together; "Waiting for: <nicks>" is its header line. Never
// outside a session; a held screen lets go by itself kLoadWaitMs + 30 s after the server's world was up (xrCoop/coop_transition.h
// LoadScreen). Main thread.
bool hold_loading_screen();
} // namespace coop
