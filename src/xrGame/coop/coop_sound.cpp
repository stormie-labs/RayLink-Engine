// Anomaly Coop — creature sounds across machines. See coop_sound.h.
#include "stdafx.h"
#include "pch_script.h"
#include "xrCoop/coop_lua_fn.h"
#include "coop_sound.h"
#include "coop_manager.h"
#include "xrCoop/coop_mode.h"
#include "coop_net.h"
#include "coop_join.h"
#include "coop_world.h"
#include "coop_sync.h"
#include "coop_remote.h"
#include "coop_players.h"
#include "xrCoop/coop_relay_rules.h"
#include "xrCoop/coop_frame_queue.h"
#include "xrCoop/coop_hash.h"
#include "xrCoop/coop_ids.h"
#include "xrCoop/coop_lua_errors.h" // lua_errors::LogBudget

#include "../xrEngine/XR_IOConsole.h"
#include "../xrEngine/xr_ioc_cmd.h"
#include "../xrEngine/GameMtlLib.h"
#include "../Include/xrRender/Kinematics.h"
#include "Level.h"
#include "Actor.h"
#include "GameObject.h"
#include "entity_alive.h"
#include "material_manager.h"
#include "actor_defs.h"
#include "ai_space.h"
#include "script_engine.h"

namespace coop
{
namespace sound
{
namespace
{
constexpr size_t kMaxOutQueue = 256; // host: sounds recorded between two frames
constexpr size_t kMaxOutStops = 64; // host: stops still queued past a full queue of starts (a squad dying at once)
constexpr u64 kDedupMs = 150; // host: same object + same file again within this: dropped
constexpr float kRatePerSec = 30.f; // host: per client
constexpr float kBurst = 40.f;
constexpr u8 kMaxPerPacket = 24;
constexpr float kMinRadius = 20.f;
constexpr float kMaxRadius = 300.f;
constexpr size_t kMaxPlaying = 48; // client
constexpr u32 kMaxPerObject = 4;
constexpr size_t kMaxExistCache = 2048;
constexpr size_t kMaxLuaQueue = 64; // Lua callbacks waiting; past it the oldest are lost, and counted
constexpr size_t kLuaPerFrame = 32; // fired in one frame; the rest wait for the next
constexpr u64 kLuaCheckMs = 2000; // how long "is the callback registered" is trusted
constexpr u64 kGroundCacheMs = 400;
constexpr float kGroundCacheMove = 0.3f;
constexpr float kGroundRay = 2.f;
constexpr u32 kLogBurst = 20;
// A trader's line (CTraderAnimation): its one sound slot. A newer line cuts the older one, a stop ends it.
constexpr u32 kTraderLineMask = u32(-1);

int g_npc_sounds = 1; // console coop_npc_sounds 0/1
float g_sound_dist = 100.f; // console coop_npc_sound_dist: hearing range of a sound that does not tell its own

// ---------------------------------------------------------------- host state
struct Outgoing
{
	NpcSound s;
	Fvector pos{};
	float radius = 100.f;
	bool matters = false; // a lost one has no repeat
	u16 skip = kNoId; // the player's character whose own machine plays this one
};
xrCriticalSection g_out_lock; // the hooks may run on the game thread
xr_vector<Outgoing> g_out;
struct Recent
{
	u16 id = kNoId;
	u32 hash = 0;
	u64 t = 0;
};
Recent g_recent[64];
u32 g_recent_next = 0;
bool g_have_clients = false; // at least one client in the world (frame() keeps it current)

struct Bucket
{
	float tokens = kBurst;
	u64 last = 0;
	relay::Bucket firm; // what goes on the reliable lane
};
xr_map<PeerId, Bucket> g_buckets;

// ---------------------------------------------------------------- client state
struct Playing
{
	u16 id = kNoId; // local numbering
	ref_sound snd;
	u16 bone = BI_NONE;
	u32 mask = 0;
	Fvector offset{};
	float volume = 1.f;
	u64 start_at = 0;
	bool started = false;
	bool follow = false;
};
// Heap: ref_sounds must be released in reset(), never by static teardown after the sound device is gone.
xr_vector<Playing>* g_playing = nullptr;
xr_map<xr_string, bool>* g_exists = nullptr;

// ---------------------------------------------------------------- Lua callbacks
enum class LuaKind : u8
{
	AvatarStep,
	NpcSound,
	NpcSoundStop,
};
struct LuaEvent
{
	LuaKind kind = LuaKind::AvatarStep;
	u16 id = kNoId;
	xr_string a; // material / path
	xr_string b; // move state
	float power = 0.f;
};
FrameQueue<LuaEvent> g_lua(kMaxLuaQueue, kLuaPerFrame);
struct Registered
{
	bool yes = false;
	u64 checked = 0;
	bool valid = false;
};
Registered g_reg_step, g_reg_snd, g_reg_stop;

// ---------------------------------------------------------------- footsteps
struct Ground
{
	Fvector pos{};
	u64 t = 0;
	u16 mtl = GAMEMTL_NONE_IDX;
};
xr_map<u16, Ground> g_ground;

struct Stats
{
	// host
	u64 recorded = 0, deduped = 0, queue_full = 0, sent = 0, packets = 0, too_far = 0, rate_dropped = 0, firm = 0;
	u64 stops = 0, stops_merged = 0, stops_sent = 0;
	// client
	u64 received = 0, played = 0, malformed = 0, no_object = 0, missing_files = 0, cut = 0, muted_local = 0;
	u64 stops_in = 0, stopped = 0;
	// footsteps and Lua
	u64 ground_picks = 0, avatar_steps = 0, avatar_jumps = 0, lua_fired = 0, lua_unregistered = 0, lua_errors = 0;
} g_st;
lua_errors::LogBudget g_log{kLogBurst};

// The dedup key of a sound: FNV-1a of its path, the basis mixed with the object id.
u32 fnv(const char* s, u16 id)
{
	u32 h = kFnv32Basis ^ id;
	for (; *s; ++s)
		h = fnv1a32_step(h, u8(*s));
	return h;
}

// ---------------------------------------------------------------- host: recording

// A creature whose sounds the clients get: NPCs, monsters and traders, never a player character.
CGameObject* relay_source(CObject* owner)
{
	CGameObject* go = owner ? smart_cast<CGameObject*>(owner) : nullptr;
	if (!go || go->ID() == 0 || go->getDestroy())
		return nullptr;
	if (!remote::is_puppet_type(go) || world::is_player_proxy(go->ID()))
		return nullptr;
	return go;
}

// Preserve the world decider's existing sound path on its own level.
bool owns_sound_sync() { return mgr().active() && mode().decides_here(); }

bool host_recording() { return g_npc_sounds && g_have_clients && g_pGameLevel && owns_sound_sync(); }

float radius_of(ref_sound& snd)
{
	if (const CSound_params* p = snd.get_params())
		if (_valid(p->max_distance) && p->max_distance > 0.f)
			return clampr(p->max_distance, kMinRadius, kMaxRadius);
	return clampr(g_sound_dist, kMinRadius, kMaxRadius);
}

// Mono file name of a sound, nullptr for stereo (always 2D in this engine) or nameless sounds.
LPCSTR relay_path(const ref_sound& snd)
{
	const CSound_source* src = snd._handle();
	if (!src || src->channels_num() != 1)
		return nullptr;
	LPCSTR name = src->file_name();
	return name && name[0] ? name : nullptr;
}

// A long line, a dying creature's last sound: a lost one is not covered by what follows.
bool matters(const ref_sound& snd, CGameObject* go)
{
	const CSound_source* src = snd._handle();
	CEntityAlive* alive = go->cast_entity_alive();
	return relay::sound_matters(src ? src->length_sec() : 0.f, alive && !alive->g_Alive());
}

void record(CGameObject* go, NpcSound& s, float radius, bool firm, u16 skip = kNoId)
{
	if (!sound_path_valid(s.path))
		return; // level sounds or odd names: the client could not open them anyway
	const u32 hash = fnv(s.path.c_str(), s.object);
	const u64 now = mgr().now_ms();
	xrCriticalSectionGuard guard(&g_out_lock);
	for (const Recent& r : g_recent)
		if (r.id == s.object && r.hash == hash && now - r.t < kDedupMs)
		{
			++g_st.deduped;
			return;
		}
	if (g_out.size() >= kMaxOutQueue)
	{
		++g_st.queue_full;
		return;
	}
	g_recent[g_recent_next++ & 63] = {s.object, hash, now};
	Outgoing o;
	o.s = std::move(s);
	o.pos = go->Position();
	o.radius = radius;
	o.matters = firm;
	o.skip = skip;
	g_out.push_back(std::move(o));
	++g_st.recorded;
}

// The authority's CSoundPlayer dropped `go`'s sounds overlapping `mask`. No dedup, no rate: a lost stop leaves a dead or
// silenced creature talking on a client. Several stops of one object with no start between them make one.
void record_stop(CGameObject* go, u32 mask)
{
	const u16 id = go->ID();
	xrCriticalSectionGuard guard(&g_out_lock);
	// the same line started again right after the stop is a new line, not a repeat to drop
	for (Recent& r : g_recent)
		if (r.id == id)
			r = Recent();
	for (auto it = g_out.rbegin(); it != g_out.rend(); ++it)
		if (it->s.object == id)
		{
			if (it->s.flags & NpcSound::Stop)
			{
				it->s.mask |= mask;
				++g_st.stops_merged;
				return;
			}
			break;
		}
	if (g_out.size() >= kMaxOutQueue + kMaxOutStops)
	{
		++g_st.queue_full;
		return;
	}
	Outgoing o;
	o.s.object = id;
	o.s.flags = u8(NpcSound::Stop | NpcSound::Mask);
	o.s.mask = mask;
	o.pos = go->Position();
	o.radius = kMaxRadius;
	o.matters = true;
	g_out.push_back(std::move(o));
	++g_st.stops;
}

// ---------------------------------------------------------------- host: sending

void host_frame()
{
	PROF_EVENT("coop/coop_sound/host_frame");
	g_have_clients = false;
	struct Target
	{
		PeerId id;
		Fvector pos;
		u16 proxy;
	};
	// Scratch of this frame: cleared, not freed, so a frame allocates nothing once they have grown.
	static xr_vector<Target> targets;
	static xr_vector<Outgoing> out;
	targets.clear();
	out.clear();
	if (g_pGameLevel)
	{
		mgr().session().for_each_joined([](const PeerInfo& p)
		{
			if (p.state != PeerState::Joined || sync::host_peer_joining(p.id))
				return;
			const u16 proxy = join::proxy_of_peer(p.id);
			CObject* o = proxy != kNoId ? Level().Objects.net_Find(proxy) : nullptr;
			if (o)
				targets.push_back({p.id, o->Position(), proxy});
		});
	}
	g_have_clients = !targets.empty() && g_npc_sounds;
	{
		xrCriticalSectionGuard guard(&g_out_lock);
		out.swap(g_out);
	}
	if (out.empty() || targets.empty())
		return;
	const u64 now = mgr().now_ms();
	for (const Target& t : targets)
	{
		Bucket& b = g_buckets[t.id];
		b.tokens = _min(kBurst, b.tokens + float(now - b.last) * kRatePerSec / 1000.f);
		b.last = now;
		Writer bodies[2] = {Writer(256), Writer(64)}; // unreliable, reliable
		u8 counts[2] = {};
		auto flush = [&](u32 lane)
		{
			if (!counts[lane])
				return;
			Writer m(bodies[lane].size() + 1);
			m.u8(counts[lane]);
			m.bytes(bodies[lane].ptr(), bodies[lane].size());
			net::host_send(t.id, Msg::EntitySound, m, lane ? Lane::Reliable : Lane::Unreliable);
			++g_st.packets;
			bodies[lane].clear();
			counts[lane] = 0;
		};
		for (const Outgoing& o : out)
		{
			if (o.s.flags & NpcSound::Stop)
			{
				// Sent after the starts recorded before it and before those after it, alone at the end of its packet (a reader
				// without the flag rejects it and loses nothing else). To every client: the start may have reached one from
				// farther than the creature is now, and a stop of nothing is a no-op there.
				flush(0);
				o.s.write(bodies[1]);
				++counts[1];
				++g_st.stops_sent;
				flush(1);
				continue;
			}
			if (o.skip == t.proxy)
				continue;
			if (o.pos.distance_to(t.pos) > o.radius)
			{
				++g_st.too_far;
				continue;
			}
			if (b.tokens < 1.f)
			{
				++g_st.rate_dropped;
				continue;
			}
			b.tokens -= 1.f;
			const u32 lane = o.matters && b.firm.take(now, relay::kFirmSoundsPerSec, relay::kFirmSoundsBurst) ? 1 : 0;
			o.s.write(bodies[lane]);
			++g_st.sent;
			g_st.firm += lane;
			if (++counts[lane] >= kMaxPerPacket)
				flush(lane);
		}
		flush(0);
		flush(1);
	}
}

// ---------------------------------------------------------------- client: playing

xr_vector<Playing>& playing()
{
	if (!g_playing)
		g_playing = xr_new<xr_vector<Playing>>();
	return *g_playing;
}

void release(Playing& p)
{
	if (p.snd._feedback())
		p.snd.stop();
	p.snd.destroy();
}

void stop_all()
{
	if (!g_playing)
		return;
	for (Playing& p : *g_playing)
		release(p);
	g_playing->clear();
}

bool sound_exists(const xr_string& path)
{
	if (!g_exists)
		g_exists = xr_new<xr_map<xr_string, bool>>();
	auto it = g_exists->find(path);
	if (it != g_exists->end())
		return it->second;
	string_path fn;
	const bool yes = !!FS.exist(fn, "$game_sounds$", path.c_str(), ".ogg");
	if (g_exists->size() >= kMaxExistCache)
		g_exists->clear();
	(*g_exists)[path] = yes;
	if (!yes && g_log.allow())
		// Not an error: sounds are outside the content manifest, so players may differ here; the line stays plain so a crash
		// report never takes it for the cause.
		::Msg("[coop] relayed NPC sound '%s' is not in this game's files", path.c_str());
	return yes;
}

Fvector point_of(const Playing& p, CGameObject* go)
{
	if (p.bone != BI_NONE)
		if (IKinematics* k = smart_cast<IKinematics*>(go->Visual()))
			if (p.bone < k->LL_BoneCount())
			{
				Fmatrix m;
				m.mul_43(go->XFORM(), k->LL_GetBoneInstance(p.bone).mTransform);
				return m.c;
			}
	Fvector v = go->Position();
	v.add(p.offset);
	return v;
}

void start(Playing& p, CGameObject* go)
{
	p.snd.play_at_pos(go, point_of(p, go), 0, 0.f);
	if (p.volume != 1.f)
		p.snd.set_volume(p.volume);
	p.started = true;
	++g_st.played;
}

void client_play(const NpcSound& s)
{
	const u16 id = join::to_local(s.object);
	CGameObject* go = world::object_here(id);
	if (!go || id == 0 || world::is_player_proxy(id) || !remote::is_remote_creature(go))
	{
		++g_st.no_object; // not online here (yet), or not a host creature
		return;
	}
	const xr_string path = s.path.c_str();
	xr_vector<Playing>& list = playing();
	const u32 mask = (s.flags & NpcSound::Mask) ? s.mask : 0;
	u32 of_object = 0;
	for (size_t i = 0; i < list.size();)
	{
		Playing& p = list[i];
		// CSoundPlayer::play on the host removed the creature's sounds with an overlapping synchro mask
		if (p.id == id && mask && (p.mask & mask))
		{
			release(p);
			list.erase(list.begin() + i);
			++g_st.cut;
			continue;
		}
		if (p.id == id)
			++of_object;
		++i;
	}
	// after the cut: the host ended the older line even when this file is not in our game
	if (!sound_exists(path))
	{
		++g_st.missing_files;
		return;
	}
	if (of_object >= kMaxPerObject || list.size() >= kMaxPlaying)
	{
		for (size_t i = 0; i < list.size(); ++i)
			if (list.size() >= kMaxPlaying || list[i].id == id)
			{
				release(list[i]);
				list.erase(list.begin() + i);
				++g_st.cut;
				break;
			}
	}
	Playing p;
	p.id = id;
	p.snd.create(path.c_str(), st_Effect, 0); // game type 0: no AI sound event for a creature that does not think
	if (!p.snd._handle())
		return;
	p.bone = (s.flags & NpcSound::Bone) ? s.bone : u16(BI_NONE);
	p.mask = mask;
	p.offset.set(s.offset[0], s.offset[1], s.offset[2]);
	p.volume = (s.flags & NpcSound::Volume) ? float(s.volume) / 100.f : 1.f;
	p.follow = (s.flags & NpcSound::Follow) != 0;
	p.start_at = mgr().now_ms() + s.delay_ms;
	list.push_back(p);
	if (!s.delay_ms)
		start(list.back(), go);

	LuaEvent e;
	e.kind = LuaKind::NpcSound;
	e.id = id;
	e.a = path;
	g_lua.push(std::move(e));
}

// The authority's CSoundPlayer dropped the creature's sounds overlapping s.mask: so do we, and Lua stops its own copy.
void client_stop(const NpcSound& s)
{
	++g_st.stops_in;
	const u16 id = join::to_local(s.object);
	if (id == kNoId || id == 0)
		return;
	if (g_playing)
	{
		xr_vector<Playing>& list = *g_playing;
		for (size_t i = 0; i < list.size();)
		{
			Playing& p = list[i];
			if (p.id == id && (p.mask & s.mask))
			{
				release(p);
				list.erase(list.begin() + i);
				++g_st.stopped;
				continue;
			}
			++i;
		}
	}
	CGameObject* go = world::object_here(id);
	if (!go || world::is_player_proxy(id) || !remote::is_remote_creature(go))
		return;
	LuaEvent e;
	e.kind = LuaKind::NpcSoundStop;
	e.id = id;
	g_lua.push(std::move(e));
}

void client_on_sound(PeerId, Reader& r)
{
	if (!is_live_mirror() || !g_pGameLevel || !g_npc_sounds)
		return;
	const u8 count = r.u8();
	for (u8 i = 0; i < count && r.ok(); ++i)
	{
		NpcSound s;
		if (!s.read(r))
		{
			++g_st.malformed;
			return;
		}
		++g_st.received;
		if (s.flags & NpcSound::Stop)
			client_stop(s);
		else
			client_play(s);
	}
}

void client_frame()
{
	PROF_EVENT("coop/coop_sound/client_frame");
	if (!g_playing)
		return;
	xr_vector<Playing>& list = *g_playing;
	const u64 now = mgr().now_ms();
	for (size_t i = 0; i < list.size();)
	{
		Playing& p = list[i];
		CGameObject* go = world::object_here(p.id);
		bool drop = !go;
		if (go)
		{
			if (!p.started)
			{
				if (now >= p.start_at)
					start(p, go);
			}
			else if (!p.snd._feedback())
				drop = true; // finished
			else if (p.follow)
				p.snd.set_position(point_of(p, go));
		}
		if (drop)
		{
			release(p);
			list.erase(list.begin() + i);
		}
		else
			++i;
	}
}

// ---------------------------------------------------------------- footsteps

// Ground material under a creature (static geometry only), GAMEMTL_NONE_IDX if nothing is below.
u16 ground_under(CGameObject* go)
{
	const u64 now = mgr().now_ms();
	Ground& g = g_ground[go->ID()];
	if (g.t && now - g.t < kGroundCacheMs && g.pos.distance_to(go->Position()) < kGroundCacheMove)
		return g.mtl;
	g.pos = go->Position();
	g.t = now;
	g.mtl = GAMEMTL_NONE_IDX;
	Fvector from = go->Position();
	from.y += 0.5f;
	collide::rq_result R;
	if (Level().ObjectSpace.RayPick(from, Fvector().set(0.f, -1.f, 0.f), kGroundRay, collide::rqtStatic, R, go) &&
	    !R.O && R.element >= 0)
	{
		const CDB::TRI* tri = Level().ObjectSpace.GetStaticTris() + R.element;
		const u16 mtl = u16(tri->material);
		if (GMLib.GetMaterialByIdx(mtl))
			g.mtl = mtl;
	}
	++g_st.ground_picks;
	return g.mtl;
}

SGameMtlPair* pair_under(CEntityAlive* creature)
{
	const u16 ground = ground_under(creature);
	if (ground == GAMEMTL_NONE_IDX)
		return nullptr;
	return GMLib.GetMaterialPair(creature->material().self_material_idx(), ground);
}

LPCSTR material_name(SGameMtlPair* pair)
{
	if (pair)
		if (SGameMtl* mt = GMLib.GetMaterialByID(pair->GetMtl1()))
			return *mt->m_Name;
	return "default";
}

LPCSTR move_state(u32 mstate)
{
	using namespace ACTOR_DEFS;
	if (mstate & mcCrouch)
		return "crouch";
	if (mstate & mcSprint)
		return "sprint";
	if (mstate & mcAccel)
		return "walk";
	return "run";
}

void queue_step(CGameObject* avatar, SGameMtlPair* pair, float power, LPCSTR state)
{
	LuaEvent e;
	e.kind = LuaKind::AvatarStep;
	e.id = avatar->ID();
	e.a = material_name(pair);
	e.b = state;
	e.power = power;
	g_lua.push(std::move(e));
}

// ---------------------------------------------------------------- Lua

bool lua_ready() { return g_pGameLevel && g_actor && (owns_sound_sync() || is_live_mirror()); }

// True if a script did AddScriptCallback(name): axr_main keeps the names in its local `intercepts` table (an
// upvalue of make_callback); calling SendScriptCallback for an unknown name prints an error with a call stack.
bool callback_registered(lua_State* L, const char* name)
{
	const int top = lua_gettop(L);
	bool yes = false;
	lua_getglobal(L, "axr_main");
	if (lua_istable(L, -1))
	{
		lua_getfield(L, -1, "make_callback");
		if (lua_isfunction(L, -1))
		{
			for (int i = 1; i < 256; ++i)
			{
				const char* up = lua_getupvalue(L, -1, i);
				if (!up)
					break;
				if (!xr_strcmp(up, "intercepts"))
				{
					if (lua_istable(L, -1))
					{
						lua_getfield(L, -1, name);
						yes = lua_istable(L, -1);
					}
					break;
				}
				lua_pop(L, 1);
			}
		}
	}
	lua_settop(L, top);
	return yes;
}

bool registered(lua_State* L, Registered& r, const char* name)
{
	const u64 now = mgr().now_ms();
	if (!r.valid || now - r.checked > kLuaCheckMs)
	{
		r.yes = callback_registered(L, name);
		r.checked = now;
		r.valid = true;
	}
	return r.yes;
}

bool fire(lua_State* L, const LuaEvent& e)
{
	const char* name = e.kind == LuaKind::AvatarStep ? "coop_avatar_step"
	    : e.kind == LuaKind::NpcSoundStop            ? "coop_npc_sound_stop"
	                                                 : "coop_npc_sound";
	Registered& reg = e.kind == LuaKind::AvatarStep ? g_reg_step : e.kind == LuaKind::NpcSoundStop ? g_reg_stop : g_reg_snd;
	if (!registered(L, reg, name))
	{
		++g_st.lua_unregistered;
		return false;
	}
	const luafn::Fail f = luafn::call_named(L, nullptr, "SendScriptCallback", nullptr, luafn::DirectLookup{8},
	    [&](lua_State* L)
	    {
		    lua_pushstring(L, name);
		    lua_pushnumber(L, lua_Number(e.id));
		    if (e.kind == LuaKind::NpcSoundStop)
			    return 2;
		    lua_pushlstring(L, e.a.data(), e.a.size());
		    if (e.kind != LuaKind::AvatarStep)
			    return 3;
		    lua_pushnumber(L, lua_Number(e.power));
		    lua_pushlstring(L, e.b.data(), e.b.size());
		    return 5;
	    },
	    0, [](lua_State*) {},
	    [&](lua_State* L)
	    {
		    ++g_st.lua_errors;
		    if (g_log.allow())
		    {
			    const char* err = lua_tostring(L, -1);
			    ::Msg("! [coop] lua error in %s (session continues): %s", name, err ? err : "?");
		    }
	    });
	if (f == luafn::Fail::None)
		++g_st.lua_fired;
	return f == luafn::Fail::None;
}

void lua_frame()
{
	PROF_EVENT("coop/coop_sound/lua_frame");
	if (g_lua.empty())
		return;
	if (!lua_ready())
	{
		g_lua.clear();
		return;
	}
	lua_State* L = ai().script_engine().lua();
	if (!L)
	{
		g_lua.clear();
		return;
	}
	g_lua.run([L](const LuaEvent& e) { fire(L, e); });
}
} // namespace

// ---------------------------------------------------------------- API

void install_server(Session&) {} // nothing a client sends here

void install_client(Endpoint& e) { e.on(Msg::EntitySound, &client_on_sound); }

void reset()
{
	{
		xrCriticalSectionGuard guard(&g_out_lock);
		g_out.clear();
		for (Recent& r : g_recent)
			r = Recent();
	}
	g_have_clients = false;
	g_buckets.clear();
	stop_all();
	xr_delete(g_playing);
	xr_delete(g_exists);
	g_lua.clear();
	g_reg_step = Registered();
	g_reg_snd = Registered();
	g_reg_stop = Registered();
	g_ground.clear();
	g_log = lua_errors::LogBudget(kLogBurst);
}

void frame()
{
	PROF_EVENT("coop/coop_sound/frame");
	if (owns_sound_sync())
		host_frame();
	else
		g_have_clients = false;
	if (is_live_mirror() && g_pGameLevel)
		client_frame();
	else
		stop_all(); // out of the world: nothing of ours may outlive the level's objects
	lua_frame();
	if (g_ground.size() > 256)
		g_ground.clear();
}

void register_console()
{
	CMD4(CCC_Integer, "coop_npc_sounds", &g_npc_sounds, 0, 1);
	CMD4(CCC_Float, "coop_npc_sound_dist", &g_sound_dist, kMinRadius, kMaxRadius);
}

void print_status()
{
	if (owns_sound_sync())
	{
		::Msg("[coop]   npc sounds out (%s): %llu recorded, %llu deduped, %llu queue full; %llu sent (%llu reliable) in %llu "
		      "packets, %llu out of range, %llu over the rate",
		    g_npc_sounds ? "on" : "off", g_st.recorded, g_st.deduped, g_st.queue_full, g_st.sent, g_st.firm, g_st.packets,
		    g_st.too_far, g_st.rate_dropped);
		::Msg("[coop]   npc sound stops out: %llu recorded, %llu merged, %llu sent", g_st.stops, g_st.stops_merged,
		    g_st.stops_sent);
	}
	else
		::Msg("[coop]   npc sounds in (%s): %llu received, %llu played, %u playing, %llu cut, %llu no object, %llu "
		      "missing files, %llu malformed, %llu local creature sounds muted; %llu stops in, %llu sounds stopped",
		    g_npc_sounds ? "on" : "off", g_st.received, g_st.played, g_playing ? (u32)g_playing->size() : 0u,
		    g_st.cut, g_st.no_object, g_st.missing_files, g_st.malformed, g_st.muted_local, g_st.stops_in,
		    g_st.stopped);
	::Msg("[coop]   steps: %llu ground picks, avatar steps %llu, jumps/landings %llu; lua callbacks %llu fired, %llu "
	      "not registered, %llu errors, %llu lost to a full queue",
	    g_st.ground_picks, g_st.avatar_steps, g_st.avatar_jumps, g_st.lua_fired, g_st.lua_unregistered,
	    g_st.lua_errors, g_lua.dropped());
}

bool player_sound_blocked(CObject* owner)
{
	if (!g_npc_sounds || !is_live_mirror() || !owner)
		return false;
	CGameObject* go = smart_cast<CGameObject*>(owner);
	if (!go || go->ID() == 0 || world::is_player_proxy(go->ID()))
		return false; // our actor; avatars play their own sounds (the player is not relayed)
	if (!remote::is_remote_creature(go))
		return false;
	++g_st.muted_local;
	return true;
}

void on_player_sound(CObject* owner, ref_sound& snd, u16 bone, u32 synchro_mask, u32 start_time)
{
	if (!host_recording())
		return;
	CGameObject* go = relay_source(owner);
	LPCSTR path = go ? relay_path(snd) : nullptr;
	if (!path)
		return;
	NpcSound s;
	s.object = go->ID();
	s.path = path;
	s.flags = NpcSound::Follow;
	if (bone != BI_NONE)
	{
		s.flags |= NpcSound::Bone;
		s.bone = bone;
	}
	if (synchro_mask)
	{
		s.flags |= NpcSound::Mask;
		s.mask = synchro_mask;
	}
	const u32 now = Device.dwTimeGlobal;
	s.delay_ms = start_time > now ? u16(_min<u32>(start_time - now, 0xffff)) : u16(0);
	record(go, s, radius_of(snd), matters(snd, go));
}

// facade: The stock sound player queries whether a cut needs replication.
bool player_stops_recorded() { return host_recording(); }

void on_player_sound_stop(CObject* owner, u32 mask, bool by_mask)
{
	if (!mask || !host_recording())
		return;
	CGameObject* go = relay_source(owner);
	if (!go)
		return;
	if (!by_mask)
	{
		// CSoundPlayer::play made room: the new start's mask cuts the same sounds on the client. A dead creature's cry may
		// not reach one (rate, range, a missing file), and the line it cut must end anyway.
		CEntityAlive* alive = go->cast_entity_alive();
		if (!alive || alive->g_Alive())
			return;
	}
	record_stop(go, mask);
}

void on_script_sound(CObject* owner, ref_sound& snd, const Fvector* at, u32 flags, float delay, float volume)
{
	if (!host_recording() || (flags & (sm_2D | sm_Looped)))
		return;
	CGameObject* go = relay_source(owner);
	LPCSTR path = go ? relay_path(snd) : nullptr;
	if (!path)
		return;
	NpcSound s;
	s.object = go->ID();
	s.path = path;
	if (at && _valid(*at))
	{
		Fvector off;
		off.sub(*at, go->Position());
		if (off.magnitude() > 1000.f)
			return; // placed far away from its owner: not this creature's sound
		if (off.square_magnitude() > EPS_S)
		{
			s.flags |= NpcSound::Offset;
			s.offset[0] = off.x;
			s.offset[1] = off.y;
			s.offset[2] = off.z;
		}
	}
	if (_valid(volume) && _abs(volume - 1.f) > 0.01f)
	{
		s.flags |= NpcSound::Volume;
		s.volume = u8(iFloor(clampr(volume, 0.f, 2.55f) * 100.f + 0.5f));
	}
	s.delay_ms = _valid(delay) && delay > 0.f ? u16(iFloor(_min(delay, 65.f) * 1000.f)) : u16(0);
	record(go, s, radius_of(snd), matters(snd, go));
}

void on_ability_sound(CObject* owner, ref_sound& snd, const Fvector& at, const CObject* skip)
{
	if (!host_recording())
		return;
	CGameObject* go = relay_source(owner);
	LPCSTR path = go ? relay_path(snd) : nullptr;
	if (!path || !_valid(at))
		return;
	Fvector off;
	off.sub(at, go->Position());
	if (off.magnitude() > 1000.f)
		return;
	NpcSound s;
	s.object = go->ID();
	s.path = path;
	s.flags = NpcSound::Offset;
	s.offset[0] = off.x;
	s.offset[1] = off.y;
	s.offset[2] = off.z;
	record(go, s, radius_of(snd), matters(snd, go), skip ? skip->ID() : kNoId);
}

void on_trader_sound(CObject* trader, ref_sound& snd)
{
	if (!host_recording())
		return;
	CGameObject* go = relay_source(trader);
	LPCSTR path = go ? relay_path(snd) : nullptr;
	if (!path)
		return;
	NpcSound s;
	s.object = go->ID();
	s.path = path;
	s.flags = u8(NpcSound::Follow | NpcSound::Mask);
	s.mask = kTraderLineMask;
	record(go, s, radius_of(snd), matters(snd, go));
}

void on_trader_sound_stop(CObject* trader, ref_sound* snd)
{
	if (!snd || !snd->_feedback() || !host_recording())
		return;
	if (CGameObject* go = relay_source(trader))
		record_stop(go, kTraderLineMask);
}

SGameMtlPair* step_pair(CEntityAlive* creature, SGameMtlPair* engine_pair)
{
	if (!creature || !mgr().active() || !g_pGameLevel || creature->ID() == 0)
		return engine_pair;
	// Monsters keep the engine's pair: CMaterialManager never tracks their ground (same on the host).
	if (!creature->cast_stalker() || !remote::is_remote_creature(creature))
		return engine_pair;
	SGameMtlPair* p = pair_under(creature);
	return p ? p : engine_pair;
}

void on_step(CGameObject* creature, SGameMtlPair* pair, float power)
{
	if (!creature || !mgr().active() || creature->ID() == 0 || !world::is_player_proxy(creature->ID()))
		return;
	++g_st.avatar_steps;
	queue_step(creature, pair, power, move_state(players::avatar_mstate(creature->ID())));
}

void on_avatar_move(CGameObject* avatar, u32 before, u32 now)
{
	using namespace ACTOR_DEFS;
	if (!avatar || !g_pGameLevel || !mgr().active())
		return;
	const u32 air = mcJump | mcFall;
	LPCSTR state = nullptr;
	float power = 1.f;
	if (!(before & mcJump) && (now & mcJump))
		state = "jump";
	else if ((before & air) && !(now & air) && !(now & mcClimb))
	{
		state = "land";
		power = (now & mcLanding2) ? 1.5f : (now & mcLanding) ? 1.2f : 0.8f;
	}
	if (!state)
		return;
	CEntityAlive* alive = avatar->cast_entity_alive();
	SGameMtlPair* pair = alive ? pair_under(alive) : nullptr;
	if (!pair && alive)
		pair = alive->material().get_current_pair();
	++g_st.avatar_jumps;
	queue_step(avatar, pair, power, state);
}
} // namespace sound
} // namespace coop
