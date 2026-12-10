#include "pch_script.h"
#include "xrEngine/FDemoRecord.h"
#include "xrEngine/FDemoPlay.h"
#include "xrEngine/Environment.h"
#include "xrEngine/IGame_Persistent.h"
#include "ParticlesObject.h"
#include "Level.h"
#include "HUDManager.h"
#include "xrServer.h"
#include "NET_Queue.h"
#include "game_cl_base.h"
#include "entity_alive.h"
#include "ai_space.h"
#include "ai_debug.h"
#include "ShootingObject.h"
#include "GameTaskManager.h"
#include "Level_Bullet_Manager.h"
#include "script_process.h"
#include "script_engine.h"
#include "../xrCoop/coop_lua_gc_budget.h"
#include "script_engine_space.h"
#include "team_base_zone.h"
#include "infoportion.h"
#include "patrol_path_storage.h"
#include "date_time.h"
#include "space_restriction_manager.h"
#include "seniority_hierarchy_holder.h"
#include "space_restrictor.h"
#include "client_spawn_manager.h"
#include "autosave_manager.h"
#include "ClimableObject.h"
#include "level_graph.h"
#include "mt_config.h"
#include "phcommander.h"
#include "map_manager.h"
#include "xrEngine/CameraManager.h"
#include "level_sounds.h"
#include "car.h"
#include "trade_parameters.h"
#include "game_cl_base_weapon_usage_statistic.h"
#include "MainMenu.h"
#include "xrEngine/XR_IOConsole.h"
#include "actor.h"
#include "player_hud.h"
#include "UI/UIGameTutorial.h"
#include "file_transfer.h"
#include "message_filter.h"
#include "demoplay_control.h"
#include "demoinfo.h"
#include "CustomDetector.h"
#include "xrPhysics/IPHWorld.h"
#include "xrPhysics/console_vars.h"
#include "../xrEngine/device.h"

#include "UIGameCustom.h"
#include "ui/UIPdaWnd.h"
#include "UICursor.h"
#include "debug_renderer.h"
#include "LevelDebugScript.h"
#include "script_attachment_manager.h"
#include "script_light_inline.h"

#include "alife_simulator.h"
#include "alife_object_registry.h"
#include "lua_sampler.h"

#include "xrCoop/coop_prefetch_life.h" // coop: SPAWN_ANTIFREEZE prefetch thread life
#include "coop/coop_spawn_commit.h" // coop: a discarded local packet has a terminal outcome
#include "coop/coop_events.h" // coop: an ownership event to an object on its way out runs at a next frame
#include "xrCoop/srv/coop_operator.h" // coop: op::redact, the command line in the log

#ifdef DEBUG
#include "level_debug.h"
#include "ai/stalker/ai_stalker.h"
#include "PhysicObject.h"
#include "PHDebug.h"
#include "debug_text_tree.h"
#endif
extern ENGINE_API bool g_dedicated_server;
extern ENGINE_API BOOL	g_bootComplete;
extern CUISequencer* g_tutorial;
extern CUISequencer* g_tutorial2;

float g_cl_lvInterp = 0.1;
u32 lvInterpSteps = 0;

#ifdef SPAWN_ANTIFREEZE
BOOL spawn_antifreeze = TRUE;
BOOL spawn_antifreeze_debug = FALSE;
// spawn_frame_budget_ms: prefetched objects (an NPC and its items, ...) stop spawning after this long in a frame and the
// ones left spawn in the next frames, so a squad that comes online no longer spawns in one frame (0: all at once)
float g_spawn_frame_budget_ms = 4.f;
// The objects the budget held back: when their turn comes they must still be online (switched offline meanwhile, the
// server's destroy found no client object to remove)
static xr_vector<u16> s_spawn_deferred;
static HANDLE prefetch_thread_signal;

// coop: the thread's life is per level and outlives nothing (xrCoop/coop_prefetch_life.h). The stock code had
// one static event for every level, a stop flag and a lock inside the CLevel, and ~CLevel freed the containers before it
// signalled the thread, without waiting: a batch in flight wrote into freed memory (0xC0000374 at level change).
struct PrefetchLock // xrSRWLock with the names of std::shared_mutex
{
	xrSRWLock raw;
	void lock() { raw.AcquireExclusive(); }
	void unlock() { raw.ReleaseExclusive(); }
	void lock_shared() { raw.AcquireShared(); }
	void unlock_shared() { raw.ReleaseShared(); }
};

class PrefetchEvent // a manual-reset Win32 event, closed by its owner
{
public:
	PrefetchEvent() : h(CreateEvent(nullptr, TRUE, FALSE, nullptr)) {}
	~PrefetchEvent()
	{
		if (h)
			CloseHandle(h);
	}
	PrefetchEvent(const PrefetchEvent&) = delete;
	PrefetchEvent& operator=(const PrefetchEvent&) = delete;
	void set() { SetEvent(h); }
	void reset() { ResetEvent(h); }
	bool wait(u32 ms) { return WaitForSingleObject(h, ms) == WAIT_OBJECT_0; }

private:
	HANDLE h;
};
static_assert(coop::prefetch::kForever == INFINITE, "coop::prefetch::kForever is passed to WaitForSingleObject");

struct LevelPrefetchLife : coop::prefetch::Life<PrefetchLock, PrefetchEvent>
{
};

struct spawn_and_prefetch_events
{
	NET_Queue_Event* spawn_events = nullptr;
    spawn_events_data_map* spawn_events_data = nullptr;
    prefetch_event_queue* prefetch_events = nullptr;
    models_set* prefetched_models = nullptr;
    LevelPrefetchLife* life = nullptr;
};

// The level's containers as the prefetch thread sees them; coop::prefetch::run calls these under the level's lock.
struct PrefetchWork
{
	using Batch = prefetch_event_queue;

	NET_Queue_Event* spawn_events;
	spawn_events_data_map* spawn_events_data;
	prefetch_event_queue* prefetch_events;
	models_set* prefetched_models;

	bool empty_locked() const
	{
		if (!prefetch_events->empty())
			return false;
		if (spawn_antifreeze_debug) Msg("[ProcessPrefetchEvents] called, but prefetch_events queue is empty");
		return true;
	}
	void take_locked(Batch& batch)
	{
		if (spawn_antifreeze_debug) Msg("[ProcessPrefetchEvents] started, queue size %d", prefetch_events->size());
		batch.swap(*prefetch_events); // move the events to temp queue, so we can continue processing prefetch_events in the main thread
	}
	bool known_locked(const xr_string& model) const { return prefetched_models->find(model) != prefetched_models->end(); }
	void prefetch(const xr_string& model)
	{
		PROF_EVENT("ProcessPrefetchEvents");
		if (spawn_antifreeze_debug) Msg("[ProcessPrefetchEvents] Prefetching model '%s' for spawn event", model.c_str());
		::Render->models_PrefetchOne(model.c_str(), false);
	}
	void remember_locked(const xr_string& model)
	{
		prefetched_models->insert(model); // add model to prefetched models set to avoid double prefetching
	}
	void deliver_locked(Batch& batch)
	{
		for (auto& E : batch)
		{
			spawn_events->insert(E.p); // reinsert the event to spawn_events queue for further processing
			spawn_events_data->emplace(E.id, E); // store the prefetch event data for later use in ProcessSpawnEvents
		}
		if (spawn_antifreeze_debug) Msg("[ProcessPrefetchEvents] finished, spawn_events queue size %d", spawn_events->queue.size());
	}
	void leaving(size_t dropped)
	{
		if (spawn_antifreeze_debug && dropped)
			Msg("[ProcessPrefetchEvents] level closing: a batch of %u spawn events in flight dropped", u32(dropped));
		if (spawn_antifreeze_debug) Msg("[ProcessPrefetchEvents] closeSignal received, destroying thread");
	}
};

u16	GetSpawnInfo(NET_Packet& P, u16& parent_id, shared_str& section)
{
    u16 dummy16, id;
    P.r_begin(dummy16);

    shared_str s_name;
    P.r_stringZ(s_name);
    section = s_name;

    string256 temp;
    P.r_stringZ(temp);

    u8 temp_gt, s_RP;
    Fvector o_Position, o_Angle;
    u16 RespawnTime;
    P.r_u8(temp_gt/*s_gameid*/);
    P.r_u8(s_RP);
    P.r_vec3(o_Position);
    P.r_vec3(o_Angle);
    P.r_u16(RespawnTime);
    P.r_u16(id);
    P.r_u16(parent_id);

    P.r_pos = 0;
    return id;
}
#endif
//-AVO

// Define a helper struct to hold the heavy data
struct ProcessNetPacket : public intrusive_base_nonatomic
{
    NET_Packet P;
};

struct ProcessGameEventsData : ProcessNetPacket
{
    prefetch_event E;
    NET_Packet PRespond;
};

namespace crash_saving {
    extern void(*save_impl)();
    static bool g_isSaving = false;
    int saveCountMax = 10;

    void _save_impl()
    {
        if (g_isSaving) return;
        if (saveCountMax <= 0) return;

        int saveCount = -1;
        g_isSaving = true;
        auto data = make_intrusive<ProcessNetPacket>();
        NET_Packet& net_packet = data->P;
        net_packet.w_begin(M_SAVE_GAME);

        xr_string path = "fatal_ctd_save_";
        xr_string path_mask(path);
        xr_string path_ext = ".scop";
        path_mask.append("*").append(path_ext);

        FS_FileSet fset_temp;
        FS.file_list(fset_temp, "$game_saves$", FS_ListFiles | FS_RootOnly, path_mask.c_str());

        xr_vector<FS_File> fset;
        for (auto& file : fset_temp)
        {
            fset.push_back(file);
        }
        struct {
            bool operator()(FS_File& a, FS_File& b) {
                return a.time_write > b.time_write;
            }
        } sortFilesDesc;
        std::sort(fset.begin(), fset.end(), sortFilesDesc);

        //Msg("save mask %s", path_mask.c_str());

        for (auto& file : fset)
        {
            string128 name;
            xr_strcpy(name, sizeof(name), file.name.c_str());
            xr_string name_string(name);
            name_string.erase(name_string.length() - path_ext.length());

            //Msg("found save file %s, save_name %s", name, name_string.c_str());

            try {
                //Msg("save number %s", name_string.substr(path.length()).c_str());
                int name_count = std::stoi(name_string.substr(path.length()).c_str());
                saveCount = name_count;
                break;
            }
            catch (...) {
                Msg("!error getting save number from %s", name);
            }
        }

        saveCount++;
        if (saveCount >= saveCountMax) {
            saveCount = 0;
        }

        path.append(std::to_string(saveCount));
        net_packet.w_stringZ(path.c_str());
        net_packet.w_u8(1);
        CLevel& level = Level();
        if (&level != nullptr)
        {
            level.Send(net_packet, net_flags(1));
        }

    }
}

CLevel::CLevel() :
    IPureClient(Device.GetTimerGlobal())
#ifdef PROFILE_CRITICAL_SECTIONS
    , DemoCS(MUTEX_PROFILE_ID(DemoCS))
#endif
{
    PROF_EVENT("CLevel::CLevel");
    g_bDebugEvents = Core.ParamsData.test(ECoreParams::debug_ge);
    game_events = xr_new<NET_Queue_Event>();

    eChangeRP = Engine.Event.Handler_Attach("LEVEL:ChangeRP", this);
    eDemoPlay = Engine.Event.Handler_Attach("LEVEL:PlayDEMO", this);
    eChangeTrack = Engine.Event.Handler_Attach("LEVEL:PlayMusic", this);
    eEnvironment = Engine.Event.Handler_Attach("LEVEL:Environment", this);
    eEntitySpawn = Engine.Event.Handler_Attach("LEVEL:spawn", this);
    m_pBulletManager = xr_new<CBulletManager>();
    m_map_manager = xr_new<CMapManager>();
    m_game_task_manager = xr_new<CGameTaskManager>();
    m_dwDeltaUpdate = u32(fixed_step * 1000);
    m_seniority_hierarchy_holder = xr_new<CSeniorityHierarchyHolder>();
    m_level_sound_manager = xr_new<CLevelSoundManager>();
    m_space_restriction_manager = xr_new<CSpaceRestrictionManager>();
    m_client_spawn_manager = xr_new<CClientSpawnManager>();
    m_autosave_manager = xr_new<CAutosaveManager>();
    m_debug_renderer = xr_new<CDebugRenderer>();
#ifdef DEBUG
    m_level_debug = xr_new<CLevelDebug>();
#endif
    m_ph_commander = xr_new<CPHCommander>();
    m_ph_commander_scripts = xr_new<CPHCommander>();
    pObjects4CrPr.clear();
    pActors4CrPr.clear();
    g_player_hud = xr_new<player_hud>();
    g_player_hud->load_default();

#ifdef SPAWN_ANTIFREEZE
    spawn_events = xr_new<NET_Queue_Event>();
    spawn_events_data = xr_new<spawn_events_data_map>();
    prefetch_events = xr_new<prefetch_event_queue>();
    prefetched_models = xr_new<models_set>();
    if (spawn_antifreeze_debug) Msg("prefetch_thread_signal CreateEvent");
    prefetch_life = xr_new<LevelPrefetchLife>(); // this level's own lock and events: no static handle shared between levels
    prefetch_lock = &prefetch_life->lock.raw;
    auto events = new spawn_and_prefetch_events({ spawn_events, spawn_events_data, prefetch_events, prefetched_models, prefetch_life });
    thread_spawn(ProcessPrefetchEvents, "Pre-Spawn Prefetcher Thread", 0, events);
    Msg("CLevel::CLevel() Spawn Antifreeze initialized");
#endif

    Msg("%s", coop::op::redact(Core.Params).c_str()); // coop: one-time tokens stay out of the log
    //crash_saving::save_impl = crash_saving::_save_impl; // CLevel ready, we can save now
}

extern CAI_Space* g_ai_space;

CLevel::~CLevel()
{
    PROF_EVENT("CLevel::~CLevel");
    lua_sampler::shutdown();
    //crash_saving::save_impl = nullptr; // CLevel not available, disable crash save
    xr_delete(g_player_hud);
    delete_data(m_script_attachments);
    delete_data(hud_zones_list);
    hud_zones_list = nullptr;
    Msg("- Destroying level");
    Engine.Event.Handler_Detach(eEntitySpawn, this);
    Engine.Event.Handler_Detach(eEnvironment, this);
    Engine.Event.Handler_Detach(eChangeTrack, this);
    Engine.Event.Handler_Detach(eDemoPlay, this);
    Engine.Event.Handler_Detach(eChangeRP, this);
    if (physics_world())
    {
        destroy_physics_world();
        xr_delete(m_ph_commander_physics_worldstep);
    }
    // destroy PSs
    for (POIt p_it = m_StaticParticles.begin(); m_StaticParticles.end() != p_it; ++p_it)
        Particles::Details::Destroy(*p_it);
    m_StaticParticles.clear();
    // Unload sounds
    // unload prefetched sounds
    sound_registry.clear();
    // unload static sounds
    for (u32 i = 0; i < static_Sounds.size(); ++i)
    {
        static_Sounds[i]->destroy();
        xr_delete(static_Sounds[i]);
    }
    static_Sounds.clear();
    xr_delete(m_level_sound_manager);
    xr_delete(m_space_restriction_manager);
    xr_delete(m_seniority_hierarchy_holder);
    xr_delete(m_client_spawn_manager);
    xr_delete(m_autosave_manager);
    xr_delete(m_debug_renderer);
    delete_data(m_debug_render_queue);
    ai().script_engine().remove_script_process(ScriptEngine::eScriptProcessorLevel);
    xr_delete(game);
    coop::spawn_commit::reset(); // coop: packets discarded with this level can no longer complete a switch
    xr_delete(game_events);

#ifdef SPAWN_ANTIFREEZE
    // coop: stop the ProcessPrefetchEvents thread and wait until it has left, then free what it used. The stock
    // code freed the containers first and signalled after, without waiting: a batch in flight wrote into freed memory.
    {
        const u32 stop_started = GetTickCount();
        const bool left = coop::prefetch::shutdown(*prefetch_life, coop::prefetch::kStopWaitMs, [this] {
            xr_delete(spawn_events);
            xr_delete(spawn_events_data);
            xr_delete(prefetch_events);
            xr_delete(prefetched_models);
            if (spawn_antifreeze_debug) Msg("prefetch_thread_signal Close");
            xr_delete(prefetch_life); // closes this level's signal and exit events
        });
        if (left)
        {
            if (spawn_antifreeze_debug) Msg("[~CLevel] prefetch thread stopped in %u ms", GetTickCount() - stop_started);
        }
        else
        {
            // never free what a live thread may still touch: the containers, the events and the lock are leaked
            Msg("! [~CLevel] the spawn prefetch thread did not stop in %u ms: its containers and events are leaked",
                coop::prefetch::kStopWaitMs);
            spawn_events = nullptr;
            spawn_events_data = nullptr;
            prefetch_events = nullptr;
            prefetched_models = nullptr;
            prefetch_life = nullptr;
        }
        prefetch_lock = nullptr;
    }
#endif

    xr_delete(m_pBulletManager);
    xr_delete(pStatGraphR);
    xr_delete(pStatGraphS);
    xr_delete(m_ph_commander);
    xr_delete(m_ph_commander_scripts);
    pObjects4CrPr.clear();
    pActors4CrPr.clear();
    ai().unload();
#ifdef DEBUG
    xr_delete(m_level_debug);
#endif
    xr_delete(m_map_manager);
    delete_data(m_game_task_manager);
    // here we clean default trade params
    // because they should be new for each saved/loaded game
    // and I didn't find better place to put this code in
    // XXX nitrocaster: find better place for this clean()
    CTradeParameters::clean();
    if (g_tutorial && g_tutorial->m_pStoredInputReceiver == this)
        g_tutorial->m_pStoredInputReceiver = nullptr;
    if (g_tutorial2 && g_tutorial2->m_pStoredInputReceiver == this)
        g_tutorial2->m_pStoredInputReceiver = nullptr;
    if (IsDemoPlay())
    {
        StopPlayDemo();
        if (m_reader)
        {
            FS.r_close(m_reader);
            m_reader = nullptr;
        }
    }
    xr_delete(m_msg_filter);
    xr_delete(m_demoplay_control);
    xr_delete(m_demo_info);
    if (IsDemoSave())
    {
        StopSaveDemo();
    }
    deinit_compression();
}

shared_str CLevel::name() const
{
    return map_data.m_name;
}

void CLevel::GetLevelInfo(CServerInfo* si)
{
    if (Server && game)
    {
        Server->GetServerInfo(si);
    }
}

void CLevel::PrefetchSound(LPCSTR name)
{
    // preprocess sound name
    string_path tmp;
    xr_strcpy(tmp, name);
    xr_strlwr(tmp);
    if (strext(tmp))
        *strext(tmp) = 0;
    shared_str snd_name = tmp;
    // find in registry
    SoundRegistryMapIt it = sound_registry.find(snd_name);
    // if find failed - preload sound
    if (it == sound_registry.end())
        sound_registry[snd_name].create(snd_name.c_str(), st_Effect, sg_SourceType);
}

// Game interface ////////////////////////////////////////////////////
int CLevel::get_RPID(LPCSTR /**name/**/)
{
    /*
    // Gain access to string
    LPCSTR	params = pLevel->r_string("respawn_point",name);
    if (0==params)	return -1;

    // Read data
    Fvector4	pos;
    int			team;
    sscanf		(params,"%f,%f,%f,%d,%f",&pos.x,&pos.y,&pos.z,&team,&pos.w); pos.y += 0.1f;

    // Search respawn point
    svector<Fvector4,maxRP>	&rp = Level().get_team(team).RespawnPoints;
    for (int i=0; i<(int)(rp.size()); ++i)
    if (pos.similar(rp[i],EPS_L))	return i;
    */
    return -1;
}

bool g_bDebugEvents = false;

void CLevel::cl_Process_Event(u16 dest, u16 type, NET_Packet& P)
{
    // Msg("--- event[%d] for [%d]",type,dest);
    CObject* O = Objects.net_Find(dest);
    if (0 == O)
    {
#ifdef DEBUG
        Msg("* WARNING: c_EVENT[%d] to [%d]: unknown dest", type, dest);
#endif
        return;
    }
    CGameObject* GO = smart_cast<CGameObject*>(O);
    if (!GO)
    {
#ifndef MASTER_GOLD
        Msg("! ERROR: c_EVENT[%d] : non-game-object", dest);
#endif
        return;
    }
    if (type != GE_DESTROY_REJECT)
    {
        if (type == GE_DESTROY)
        {
            Game().OnDestroy(GO);
        }
        GO->OnEvent(P, type);
    }
    else
    {
        // handle GE_DESTROY_REJECT here
        u32 pos = P.r_tell();
        u16 id = P.r_u16();
        P.r_seek(pos);
        bool ok = true;
        CObject* D = Objects.net_Find(id);
        if (0 == D)
        {
#ifndef MASTER_GOLD
            Msg("! ERROR: c_EVENT[%d] : unknown dest", id);
#endif
            ok = false;
        }
        CGameObject* GD = smart_cast<CGameObject*>(D);
        if (!GD)
        {
#ifndef MASTER_GOLD
            Msg("! ERROR: c_EVENT[%d] : non-game-object", id);
#endif
            ok = false;
        }
        // coop: the holder hears "taken out" only of a child that is a game object
        // here. In single player every child of an online holder is one; on a co-op client it may be none (its spawn was
        // dropped, its entity is gone), and a box then erased the end of its list, a trader read a null item
        // (xrCoop/coop_container_rules.h)
        if (ok)
        {
            GO->OnEvent(P, GE_OWNERSHIP_REJECT);
            Game().OnDestroy(GD);
            GD->OnEvent(P, GE_DESTROY);
        }
        else
            Msg("[coop] destroy of %u held by %u: no game object here, the holder is not told", u32(id), u32(dest));
    }
}

//AVO: used by SPAWN_ANTIFREEZE (by alpet, edited by demonized)
#ifdef SPAWN_ANTIFREEZE
bool CLevel::PostponedSpawnFind(u16 id, const NET_Event& E) const
{
    auto data = make_intrusive<ProcessNetPacket>();
    NET_Packet& P = data->P;
    E.implication(P);
    return PostponedSpawnFind(id, P);
}

bool CLevel::PostponedSpawnFind(u16 id, NET_Packet& P) const
{
    u16 parent_id;
    shared_str section;
    return id == GetSpawnInfo(P, parent_id, section);
}

bool CLevel::PostponedSpawn(u16 id)
{
    PROF_EVENT("ProcessGameEvents PostponedSpawn");

    xrSRWLockGuard g(prefetch_lock, true);
    auto queue = prefetch_events;
    auto it = std::find_if(queue->begin(), queue->end(), [id, this](prefetch_event& E) { return PostponedSpawnFind(id, E.p); });

    auto& queue2 = spawn_events->queue;
    auto it2 = std::find_if(queue2.begin(), queue2.end(), [id, this](const NET_Event& E) { return PostponedSpawnFind(id, E); });
    return it != queue->end() || it2 != queue2.end();
}

int CLevel::GetSpawnEventPriority(const NET_Event& e) const
{
    if (e.ID == M_EVENT)
        return 0;

    if (e.ID == M_SPAWN) {
        auto data = make_intrusive<ProcessNetPacket>();
        NET_Packet& P = data->P;
        e.implication(P);

        u16 parent_id = 0;
        shared_str section;
        GetSpawnInfo(P, parent_id, section);
        if (parent_id < 0xFFFF)
            return 1;

        return 2;
    }

    return 0;
}

bool CLevel::SpawnEventCompare(const NET_Event& a, const NET_Event& b) const
{
    return GetSpawnEventPriority(a) > GetSpawnEventPriority(b);
}

// demonized: If called manually, be aware of ProcessPrefetchEvents thread, which may modify spawn_events queue at the same time, maybe fix later
void CLevel::SortSpawnEventsQueue()
{
    xrSRWLockGuard g(prefetch_lock);
    auto& queue = spawn_events->queue;
    std::stable_sort(queue.begin(), queue.end(), [this](const NET_Event& a, const NET_Event& b) { return SpawnEventCompare(a, b); });
}

void CLevel::ProcessPrefetchEvents(void* args)
{
    auto events = reinterpret_cast<spawn_and_prefetch_events*>(args);
    PrefetchWork work{ events->spawn_events, events->spawn_events_data, events->prefetch_events, events->prefetched_models };
    LevelPrefetchLife* life = events->life;
    delete events;

    // coop: the stock loop, with the stop protocol of coop_prefetch_life.h (stop flag and signal resets under the
    // level's lock, early stop between models, no write once closing, `exited` set as the very last action)
    coop::prefetch::run(*life, work);
}

// demonized: If called manually, be aware of ProcessPrefetchEvents thread, which may modify spawn_events queue at the same time, maybe fix later
void CLevel::ProcessSpawnEvents()
{
    PROF_EVENT("ProcessSpawnEvents");

    xr_vector<NET_Event> events_to_process;
    spawn_events_data_map spawn_events_data_copy;
	{
		xrSRWLockGuard g(prefetch_lock);
		if (!spawn_events->queue.empty())
		{
			events_to_process.swap(spawn_events->queue);
		}
        if (!spawn_events_data->empty())
        {
            spawn_events_data_copy.swap(*spawn_events_data);
        }
	}

	// Over the budget, objects without a parent wait for the next frame, and so do their items; the items of the ones
	// spawned spawn with them (the queue has the objects first, then the items)
	const u64 deadline = g_spawn_frame_budget_ms > 0.f ? CPU::QPC() + u64(double(g_spawn_frame_budget_ms) * double(CPU::qpc_freq) / 1000.0) : 0;
	bool spawned_one = false;
	xr_vector<NET_Event> deferred;
	xr_vector<u16> deferred_ids;

	for (const auto& E : events_to_process)
	{
		auto data = make_intrusive<ProcessNetPacket>();
		u16 ID, dest, type;
		NET_Packet& P = data->P;
		ID = E.ID;
		dest = E.destination;
		type = E.type;
		E.implication(P);

		u16 parent_id;
		shared_str section;
		u16 obj_id = GetSpawnInfo(P, parent_id, section);

		if (deadline && (parent_id == 0xffff ? spawned_one && CPU::QPC() > deadline
		                                     : std::find(deferred_ids.begin(), deferred_ids.end(), parent_id) != deferred_ids.end()))
		{
			deferred.push_back(E);
			deferred_ids.push_back(obj_id);
			if (std::find(s_spawn_deferred.begin(), s_spawn_deferred.end(), obj_id) == s_spawn_deferred.end())
				s_spawn_deferred.push_back(obj_id);
			continue;
		}
		if (parent_id == 0xffff)
			spawned_one = true;
		bool was_deferred = false;
		{
			auto it = std::find(s_spawn_deferred.begin(), s_spawn_deferred.end(), obj_id);
			if (it != s_spawn_deferred.end())
			{
				s_spawn_deferred.erase(it);
				was_deferred = true;
			}
		}

		if (spawn_antifreeze_debug) Msg("[ProcessSpawnEvents] spawning section %s, obj_id %d, parent_id %d, event_id %d", section.c_str(), obj_id, parent_id, dest);

		// demonized: If item is II_BOLT class - go through anyway
		if (pSettings->line_exist(section.c_str(), "class") && strstr(pSettings->r_string(section.c_str(), "class"), "II_BOLT") != nullptr)
		{
			// demonized: this is a sin, but its an easy way
			goto spawn;
		}

        // If the object was in alife, but now its absent, skip it
        auto spawn_data_it = spawn_events_data_copy.find(obj_id);
        if (spawn_data_it != spawn_events_data_copy.end())
        {
            if (spawn_data_it->second.hasAlifeObject)
            {
                auto obj = ai().alife().objects().object(obj_id);
                if (!obj || (was_deferred && !obj->m_bOnline))
                {
                    if (spawn_antifreeze_debug) Msg("![ProcessSpawnEvents] object absent or offline, do not spawn, section %s, obj_id %d, parent_id %d, event_id %d", section.c_str(), obj_id, parent_id, dest);
                    coop::spawn_commit::discard(P); // coop: the tagged attempt will not reach net_Spawn
                    continue;
                }
            }
        }        

		// If there is a parent of this object, check if its still in alife
		if (parent_id != 0xffff)
		{
			auto parent_obj = ai().alife().objects().object(parent_id);
			if (!parent_obj || !parent_obj->m_bOnline)
			{
				if (spawn_antifreeze_debug) Msg("![ProcessSpawnEvents] parent object is not in alife, do not spawn, section %s, obj_id %d, parent_id %d, event_id %d", section.c_str(), obj_id, parent_id, dest);
				coop::spawn_commit::discard(P); // coop: the tagged attempt will not reach net_Spawn
				continue;
			}
		}

	spawn:
		u16 dummy16;
		P.r_begin(dummy16);
		const u64 t0 = g_bEnableStatGather ? CPU::QPC() : 0;
		cl_Process_Spawn(P);
		// A long one to the log (stat_frame_pacing)
		if (t0)
		{
			const double ms = double(CPU::QPC() - t0) * 1000.0 / double(CPU::qpc_freq);
			if (ms > 10.0)
				Msg("* [Spawn] %.1f ms: %s", ms, section.c_str());
		}
	}

	if (!deferred.empty())
	{
		// Before the ones prefetched since, with their prefetch data
		xrSRWLockGuard g(prefetch_lock);
		auto& queue = spawn_events->queue;
		queue.insert(queue.begin(), deferred.begin(), deferred.end());
		for (u16 id : deferred_ids)
		{
			auto it = spawn_events_data_copy.find(id);
			if (it != spawn_events_data_copy.end())
				spawn_events_data->emplace(id, it->second);
		}
	}
}
#endif

void CLevel::ProcessGameEvents()
{
	PROF_EVENT("ProcessGameEvents");

	xr_vector<NET_Event> events_to_process;
	xr_vector<prefetch_event> events_to_prefetch;
	{
		xrSRWLockGuard g(prefetch_lock);
		if (!game_events->queue.empty())
		{
			events_to_process.swap(game_events->queue);
		}
	}

	// Game events
	{
		for (auto it = events_to_process.begin(); it != events_to_process.end(); )
		{
			PROF_EVENT("ProcessGameEvents game_events queue");
			u16 ID = it->ID;
			u16 dest = it->destination;
			u16 type = it->type;

			auto data = make_intrusive<ProcessGameEventsData>();
			auto& P = data->P;
			it->implication(P);

//AVO: spawn antifreeze implementation, originally by alpet, reritten by demonized
#ifdef SPAWN_ANTIFREEZE
			// coop: a map server has no load screen to keep g_bootComplete down while the level's first spawns come: postponed,
			// its zones would update before the actor stands (a level script would meet db.actor nil on every load)
			if (spawn_antifreeze && g_bootComplete && (!g_dedicated_server || g_actor))
			{
				// Postpone M_EVENT for postponed spawns
				//if (M_EVENT == ID && PostponedSpawn(dest))
				//{
				//	game_events->insert(P);
				//	Msg("[ProcessGameEvents] postponed M_EVENT, object in prefetch queue: obj_id %d", dest);
				//	it = game_events->queue.erase(it); // remove current event
				//	continue;
				//}

				// add to prefetch_events queue for postponed spawn
				if (M_SPAWN == ID)
				{
					PROF_EVENT("ProcessGameEvents M_SPAWN");

					u16 parent_id;
					shared_str section;
					u16 obj_id = GetSpawnInfo(P, parent_id, section);

					static auto isValidToPrefetch = [](u16 parent_id, shared_str& section, u16 obj_id, NET_Packet& P) {
						if (pSettings->line_exist("spawn_antifreeze_ignore", section))
						{
							return false;
						}

						bool valid = true;

						if (pSettings->line_exist(section.c_str(), "class"))
						{
							auto c = pSettings->r_string(section.c_str(), "class");

							// Do not prefetch fake missiles of a weapon
							valid &= strstr(c, "G_RPG7") == nullptr;
							valid &= strstr(c, "G_FAKE") == nullptr;

							// Do not prefetch helicopters
							valid &= strstr(c, "C_HLCP") == nullptr;
						}

						return valid;
					};

					if (isValidToPrefetch(parent_id, section, obj_id, P))
					{
						models_set models;

						static auto safe_insert = [](models_set& models, LPCSTR model) {
							if (model)
							{
								string_path modelWithoutExtension;
								xr_strcpy(modelWithoutExtension, model);
								xr_strlwr(modelWithoutExtension);
								if (strext(modelWithoutExtension)) *strext(modelWithoutExtension) = 0;

								if (xr_strcmp(modelWithoutExtension, "") != 0 && xr_strcmp(modelWithoutExtension, ".ogf") != 0)
									models.insert(modelWithoutExtension);
							}
						};

						// Insert visual from ltx
						if (pSettings->line_exist(section, "visual"))
						{
							safe_insert(models, pSettings->r_string(section, "visual"));
						}

						// Corpse visual
						/*if (pSettings->line_exist(section, "corpse_visual"))
						{
							safe_insert(models, pSettings->r_string(section, "corpse_visual"));
						}*/

						// Bloodsucker visual
						/*if (pSettings->line_exist(section, "Predator_Visual"))
						{
							safe_insert(models, pSettings->r_string(section, "Predator_Visual"));
						}*/

						auto obj = ai().alife().objects().object(obj_id);

						// Actual visual from alife object
						if (obj && obj->visual())
						{
							safe_insert(models, obj->visual()->get_visual());
						}

						if (!models.empty())
						{
							auto& E = data->E;
							E.p = P;
							E.models = models;
                            E.id = obj_id;
                            E.hasAlifeObject = obj != nullptr;

							events_to_prefetch.push_back(E);

							if (spawn_antifreeze_debug) Msg("[ProcessGameEvents] added M_SPAWN to prefetch_events: section %s, obj_id %d, parent_id %d, event_id %d", section.c_str(), obj_id, parent_id, dest);
							it++; // Move to next event
							continue;
						}
					}					
				}
			}
#endif
//-AVO
			it++; // Move to next event
			switch (ID)
			{
			case M_SPAWN:
				{
					PROF_EVENT("ProcessGameEvents M_SPAWN");

#ifdef SPAWN_ANTIFREEZE
					if (spawn_antifreeze_debug)
					{
						u16 parent_id;
						shared_str section;
						u16 obj_id = GetSpawnInfo(P, parent_id, section);
						Msg("[ProcessGameEvents] M_SPAWN: section %s, obj_id %d, parent_id %d, event_id %d", section.c_str(), obj_id, parent_id, dest);
					}
#endif

					u16 dummy16;
					P.r_begin(dummy16);
					cl_Process_Spawn(P);
					break;
				}
			case M_EVENT:
				{
					PROF_EVENT("ProcessGameEvents M_EVENT");
					// coop: on a mirror nothing is handed to a game object on its way out (freed by the destroy queue,
					// what it took would point at it): the event as it came (`it` is past it) runs at a next frame
					if (coop::events::client_hold_event(dest, type))
					{
						xrSRWLockGuard g(prefetch_lock);
						game_events->queue.push_back(*(it - 1));
						break;
					}
					cl_Process_Event(dest, type, P);
					break;
				}
			case M_MOVE_PLAYERS:
				{
					PROF_EVENT("ProcessGameEvents M_MOVE_PLAYERS");
					u8 Count = P.r_u8();
					for (u8 i = 0; i < Count; i++)
					{
						u16 ID = P.r_u16();
						Fvector NewPos, NewDir;
						P.r_vec3(NewPos);
						P.r_vec3(NewDir);
						CActor* OActor = smart_cast<CActor*>(Objects.net_Find(ID));
						if (0 == OActor)
							break;
						OActor->MoveActor(NewPos, NewDir);
					}
					auto& PRespond = data->PRespond;
					PRespond.w_begin(M_MOVE_PLAYERS_RESPOND);
					Send(PRespond, net_flags(TRUE, TRUE));
					break;
				}
			case M_STATISTIC_UPDATE:
				{
					PROF_EVENT("ProcessGameEvents M_STATISTIC_UPDATE");
					if (GameID() != eGameIDSingle)
						Game().m_WeaponUsageStatistic->OnUpdateRequest(&P);
					break;
				}
			case M_FILE_TRANSFER:
				{
					PROF_EVENT("ProcessGameEvents M_FILE_TRANSFER");
					if (m_file_transfer) // in case of net_Stop
						m_file_transfer->on_message(&P);
					break;
				}
			case M_GAMEMESSAGE:
				{
					PROF_EVENT("ProcessGameEvents M_GAMEMESSAGE");
					Game().OnGameMessage(P);
					break;
				}
			default:
				{
					VERIFY(0);
					break;
				}
			}
		}
	}

#ifdef SPAWN_ANTIFREEZE
	if (!events_to_prefetch.empty())
	{
		xrSRWLockGuard g(prefetch_lock);
		prefetch_events->insert(prefetch_events->end(), events_to_prefetch.begin(), events_to_prefetch.end());
		coop::prefetch::wake_locked(*prefetch_life);
	}
#endif

	if (OnServer() && GameID() != eGameIDSingle)
		Game().m_WeaponUsageStatistic->Send_Check_Respond();
}

#ifdef DEBUG_MEMORY_MANAGER
extern Flags32 psAI_Flags;
extern float debug_on_frame_gather_stats_frequency;

struct debug_memory_guard
{
    inline debug_memory_guard()
    {
        mem_alloc_gather_stats(!!psAI_Flags.test(aiDebugOnFrameAllocs));
        mem_alloc_gather_stats_frequency(debug_on_frame_gather_stats_frequency);
    }
};
#endif

void CLevel::MakeReconnect()
{
	if (!Engine.Event.Peek("KERNEL:disconnect"))
	{
		Engine.Event.Defer("KERNEL:disconnect");
		char const* server_options = nullptr;
		char const* client_options = nullptr;
		if (m_caServerOptions.c_str())
		{
			server_options = xr_strdup(*m_caServerOptions);
		}
		else
		{
			server_options = xr_strdup("");
		}
		if (m_caClientOptions.c_str())
		{
			client_options = xr_strdup(*m_caClientOptions);
		}
		else
		{
			client_options = xr_strdup("");
		}
		Engine.Event.Defer("KERNEL:start", size_t(server_options), size_t(client_options));
	}
}

BOOL mt_ph_commander = FALSE;
BOOL mt_TaskManager = FALSE;
extern BOOL psLua_ParallelGC;
extern int psLua_ParallelGC_Paced;
extern int psLua_GCFinalizeUs;

static void lua_gc_cycle_log(lua_State* L)
{
    if (g_bEnableStatGather)
        Msg("* [Lua GC] cycle done, heap %d MB; atomic ms: left-overs %.1f, weak + roots %.1f, written tables %.1f, "
            "userdata separated %.1f (%d visited, %d to finalize, %d without __gc), marked %.1f, clearing weak "
            "tables %.1f", lua_gc(L, LUA_GCCOUNT, 0) / 1024,
            lua_gc(L, LUA_GCXRATOMIC, 0) / 1000.f, lua_gc(L, LUA_GCXRATOMIC, 1) / 1000.f,
            lua_gc(L, LUA_GCXRATOMIC, 2) / 1000.f, lua_gc(L, LUA_GCXRATOMIC, 3) / 1000.f,
            lua_gc(L, LUA_GCXRATOMIC, 6), lua_gc(L, LUA_GCXRATOMIC, 7), lua_gc(L, LUA_GCXRATOMIC, 8),
            lua_gc(L, LUA_GCXRATOMIC, 5) / 1000.f, lua_gc(L, LUA_GCXRATOMIC, 4) / 1000.f);
}

// lua_cpcall discards what the function returns: the count goes out through its argument
static int lua_gc_finalize_cf(lua_State* L)
{
    int* steps = static_cast<int*>(lua_touserdata(L, 1));
    *steps = lua_gc(L, LUA_GCXRFINALIZE, psLua_GCFinalizeUs);
    return 0;
}

// The paced parallel GC's finalize phase on this thread, protected: a finalizer's error goes to the log
static void lua_gc_finalize_step()
{
    static int s_count = 0;
    static u64 s_ticks = 0;
    lua_State* L = ai().script_engine().lua();
    const u64 t0 = CPU::QPC();
    int n = 0;
    if (lua_cpcall(L, lua_gc_finalize_cf, &n) != 0)
    {
        // The error message is left on the stack
        Msg("! [Lua GC] a finalizer failed: %s", lua_isstring(L, -1) ? lua_tostring(L, -1) : "?");
        lua_pop(L, 1);
        n = 1;
    }
    if (n > 0)
    {
        s_count += n;
        s_ticks += CPU::QPC() - t0;
    }
    else if (s_count)
    {
        // The phase ended (the call before was its last)
        if (g_bEnableStatGather)
            Msg("* [Lua GC] finalizers: %d steps, %.1f ms on the main thread", s_count,
                double(s_ticks) * 1000.0 / double(CPU::qpc_freq));
        lua_gc_cycle_log(L);
        s_count = 0;
        s_ticks = 0;
    }
}

void CLevel::OnFrame()
{
	PROF_EVENT("CLevel::OnFrame()");

	if (psLua_ParallelGC && psLua_ParallelGC_Paced && Device.LuaGC)
		lua_gc_finalize_step();

	CALifeUpdateManager::catch_up();

    // demonized: update wallmarks before rendering
    ::Render->update_Wallmarks();

#ifdef DEBUG_MEMORY_MANAGER
    debug_memory_guard __guard__;
#endif
#ifdef DEBUG
    DBG_RenderUpdate();
#endif
	Fvector temp_vector;
	m_feel_deny.feel_touch_update(temp_vector, 0.f);
	if (GameID() != eGameIDSingle)
		psDeviceFlags.set(rsDisableObjectsAsCrows, true);
	else
		psDeviceFlags.set(rsDisableObjectsAsCrows, false);
	// commit events from bullet manager from prev-frame
	Device.Statistic->TEST0.Begin();
	BulletManager().CommitEvents();
	Device.Statistic->TEST0.End();
	// Client receive
	if (net_isDisconnected())
	{
		if (OnClient() && GameID() != eGameIDSingle)
		{
#ifdef DEBUG
            Msg("--- I'm disconnected, so clear all objects...");
#endif
			ClearAllObjects();
		}
		Engine.Event.Defer("kernel:disconnect");
		return;
	}
	else
	{
		Device.Statistic->netClient1.Begin();
		ClientReceive();
		Device.Statistic->netClient1.End();
	}
	
	ProcessGameEvents();
#ifdef SPAWN_ANTIFREEZE
	{
		bool queueEmpty = false;
		{
			xrSRWLockGuard g(prefetch_lock);
			queueEmpty = spawn_events->queue.empty();
		}
		if (!queueEmpty)
		{
			SortSpawnEventsQueue();
			ProcessSpawnEvents();
		}
	}
#endif

	if (m_bNeed_CrPr)
		make_NetCorrectionPrediction();
	if (g_mt_config.test(mtMap))
		Device.seqParallel.push_back(xr_make_delegate(m_map_manager, &CMapManager::Update));
	else
		MapManager().Update();

    if (!mt_TaskManager && Device.dwPrecacheFrame == 0)
        GameTaskManager().UpdateTasks();

	// Inherited update
	inherited::OnFrame();
	// Draw client/server stats
	if (!g_dedicated_server && psDeviceFlags.test(rsStatistic))
	{
		CGameFont* F = UI().Font().pFontDI;
		if (!psNET_direct_connect)
		{
			if (IsServer())
			{
				const IServerStatistic* S = Server->GetStatistic();
				F->SetHeightI(0.015f);
				F->OutSetI(0.0f, 0.5f);
				F->SetColor(D3DCOLOR_XRGB(0, 255, 0));
				F->OutNext("IN:  %4d/%4d (%2.1f%%)", S->bytes_in_real, S->bytes_in,
				           100.f * float(S->bytes_in_real) / float(S->bytes_in));
				F->OutNext("OUT: %4d/%4d (%2.1f%%)", S->bytes_out_real, S->bytes_out,
				           100.f * float(S->bytes_out_real) / float(S->bytes_out));
				F->OutNext("client_2_sever ping: %d", net_Statistic.getPing());
				F->OutNext("SPS/Sended : %4d/%4d", S->dwBytesPerSec, S->dwBytesSended);
				F->OutNext("sv_urate/cl_urate : %4d/%4d", psNET_ServerUpdate, psNET_ClientUpdate);
				F->SetColor(D3DCOLOR_XRGB(255, 255, 255));
				struct net_stats_functor
				{
					xrServer* m_server;
					CGameFont* F;

					void operator()(IClient* C)
					{
						m_server->UpdateClientStatistic(C);
						F->OutNext("0x%08x: P(%d), BPS(%2.1fK), MRR(%2d), MSR(%2d), Retried(%2d), Blocked(%2d)",
						           //Server->game->get_option_s(*C->Name,"name",*C->Name),
						           C->ID.value(),
						           C->stats.getPing(),
						           float(C->stats.getBPS()), // /1024,
						           C->stats.getMPS_Receive(),
						           C->stats.getMPS_Send(),
						           C->stats.getRetriedCount(),
						           C->stats.dwTimesBlocked);
					}
				};
				net_stats_functor tmp_functor;
				tmp_functor.m_server = Server;
				tmp_functor.F = F;
				Server->ForEachClientDo(tmp_functor);
			}
			if (IsClient())
			{
				IPureClient::UpdateStatistic();
				F->SetHeightI(0.015f);
				F->OutSetI(0.0f, 0.5f);
				F->SetColor(D3DCOLOR_XRGB(0, 255, 0));
				F->OutNext("client_2_sever ping: %d", net_Statistic.getPing());
				F->OutNext("sv_urate/cl_urate : %4d/%4d", psNET_ServerUpdate, psNET_ClientUpdate);
				F->SetColor(D3DCOLOR_XRGB(255, 255, 255));
				F->OutNext("BReceivedPs(%2d), BSendedPs(%2d), Retried(%2d), Blocked(%2d)",
				           net_Statistic.getReceivedPerSec(),
				           net_Statistic.getSendedPerSec(),
				           net_Statistic.getRetriedCount(),
				           net_Statistic.dwTimesBlocked);
#ifdef DEBUG
                if (!pStatGraphR)
                {
                    pStatGraphR = xr_new<CStatGraph>();
                    pStatGraphR->SetRect(50, 700, 300, 68, 0xff000000, 0xff000000);
                    //m_stat_graph->SetGrid(0, 0.0f, 10, 1.0f, 0xff808080, 0xffffffff);
                    pStatGraphR->SetMinMax(0.0f, 65536.0f, 1000);
                    pStatGraphR->SetStyle(CStatGraph::stBarLine);
                    pStatGraphR->AppendSubGraph(CStatGraph::stBarLine);
                }
                pStatGraphR->AppendItem(float(net_Statistic.getBPS()), 0xff00ff00, 0);
                F->OutSet(20.f, 700.f);
                F->OutNext("64 KBS");
#endif
			}
		}
	}
	else
	{
#ifdef DEBUG
        if (pStatGraphR)
            xr_delete(pStatGraphR);
#endif
	}
#ifdef DEBUG
    g_pGamePersistent->Environment().m_paused = m_bEnvPaused;
#endif
	g_pGamePersistent->Environment().SetGameTime(GetEnvironmentGameDayTimeSec(),
	                                             game->GetEnvironmentGameTimeFactor());
	if (!mt_ph_commander)
	{
		PROF_EVENT("m_ph_commander");
		ai().script_engine().script_process(ScriptEngine::eScriptProcessorLevel)->update();

		m_ph_commander->update();
		m_ph_commander_scripts->update();
	}

	// update static sounds
	if (!g_dedicated_server)
	{
		if (g_mt_config.test(mtLevelSounds))
		{
			Device.seqParallel.push_back(xr_make_delegate(
				m_level_sound_manager, &CLevelSoundManager::Update));
		}
		else
			m_level_sound_manager->Update();
	}

	// defer LUA-GC-STEP
	if (g_mt_config.test(mtLUA_GC))
		Device.seqParallel.push_back(xr_make_delegate(this, &CLevel::script_gc));
	else
		script_gc();
	if (pStatGraphR)
	{
		static float fRPC_Mult = 10.0f;
		static float fRPS_Mult = 1.0f;
		pStatGraphR->AppendItem(float(m_dwRPC) * fRPC_Mult, 0xffff0000, 1);
		pStatGraphR->AppendItem(float(m_dwRPS) * fRPS_Mult, 0xff00ff00, 0);
	}

	for (auto& pair : m_script_attachments)
		pair.second->Update();
}

int psLUA_GCSTEP = 300;
int psLua_ParallelGCStep = 75;
// lua_parallel_gc_paced: the parallel GC steps only while collecting is due (a cycle running, or the heap near the size
// Lua's pause starts the next at: setpause, 200% is twice what the last cycle left), in slices of ~0.5 ms of the
// collector's own steps. Started at once, the cycles ran back to back and each one's atomic phase (a single step, ~30 ms
// on the Steam Deck with GAMMA) held a frame about once a second; and lua_gc's step runs until the heap is smaller, a
// whole finalize or sweep phase at once (120-140 ms) in larger cycles. Due a little before Lua's own start, so the
// cycles are stepped here rather than inside scripts. 2: also the userdata to be finalized separated in steps after
// the atomic phase rather than in it (walking all userdata, ~300k with GAMMA, made it 40-55 ms)
int psLua_ParallelGC_Paced = 1;
// lua_gc_pause: Lua's GC pause (setpause, %: the next cycle starts when the heap is that much of what the last one
// left), 0 leaves it to scripts (200)
int psLua_GCPause = 0;
// lua_gc_finalize_us: with the paced parallel GC the finalizers (their __gc: game code) run on the main thread at the
// start of the level's frame, for up to this many microseconds a frame, not on the parallel GC's thread
int psLua_GCFinalizeUs = 1000;
// Zero keeps the original paced worker loop. A positive value bounds each native slice between GC steps.
int psLua_GCWorkerSliceUs = 0;
int psLua_GCAdaptiveBudget = 0;
extern BOOL psLua_ParallelGC;
extern BOOL psLua_ParallelGC_debug;

void CLevel::script_gc()
{
	if (mt_ph_commander)
	{
		PROF_EVENT("m_ph_commander");
		mt_timed_sum t(mt_t_level_scripts);
		ai().script_engine().script_process(ScriptEngine::eScriptProcessorLevel)->update();

		m_ph_commander->update();
		m_ph_commander_scripts->update();
	}
	if (!(psLua_ParallelGC && Device.LuaGC))
	{
		PROF_EVENT("CLevel::script_gc");
		lua_gc(ai().script_engine().lua(), LUA_GCXRDEFER, 0); // no parallel GC: scripts' allocations step it
		lua_gc(ai().script_engine().lua(), LUA_GCSTEP, psLUA_GCSTEP);
	}
	
}

// demonized: bind LuaGC call to be available in device.cpp
bool CLevel::Load(u32 dwNum)
{
    inherited::Load(dwNum);
    Msg("Device.LuaGC bind");
    Device.LuaGC.bind(&CLevel::LuaGC);
    Device.LuaGCDebug.bind(&CLevel::LuaGCDebug);
    return true;
}

// demonized: called from Device, via Device.LuaGC pointer
int CLevel::LuaGC()
{
    static coop::lua_gc_budget::Controller adaptive_budget;
    static bool adaptive_was_enabled = false;
    static u64 last_adaptive_report = 0;
    const bool adaptive_enabled = psLua_GCAdaptiveBudget != 0;
    if (adaptive_enabled && !adaptive_was_enabled)
        adaptive_budget.reset();
    adaptive_was_enabled = adaptive_enabled;
    lua_State* L = ai().script_engine().lua();
    // The atomic phase (one step, ~30 ms) only here, while the frame renders, never in a script that allocates
    lua_gc(L, LUA_GCXRDEFER, psLua_ParallelGC_Paced);
    if (Device.LuaGCCount == 1) // the frame's first call
    {
        static int pause_set = 0;
        if (psLua_GCPause && psLua_GCPause != pause_set)
        {
            lua_gc(L, LUA_GCSETPAUSE, psLua_GCPause);
            pause_set = psLua_GCPause;
        }
        // The steps scripts made since the last (stat_frame_pacing): their time, the GC states long ones began in
        // (0 pause, 1 propagate, 2 atomic, 3 sweep strings, 4 sweep, 5 finalize, 6 userdata separation)
        const int inline_us = lua_gc(L, LUA_GCXRINLINE, 0);
        const int slow = lua_gc(L, LUA_GCXRSLOW, 0);
        if (inline_us > 5000 && g_bEnableStatGather)
            Msg("* [Lua GC] steps in scripts %.1f ms, long ones in states 0x%x", inline_us / 1000.f, slow);
    }
    if (!psLua_ParallelGC_Paced)
        return lua_gc(L, LUA_GCSTEP, psLua_ParallelGCStep);
    if (!lua_gc(L, LUA_GCXRDUE, 90))
        return 1; // nothing to do yet
    if (adaptive_enabled)
    {
        const int slice_us = adaptive_budget.slice_us();
        const u64 t0 = CPU::QPC();
        const int result = lua_gc(L, LUA_GCXRTIMEDSTEP, slice_us);
        const int elapsed_us = int(double(CPU::QPC() - t0) * 1000000.0 / double(CPU::qpc_freq));
        const int debt_kb = lua_gc(L, LUA_GCXRDEBTKB, 0);
        const int heap_kb = lua_gc(L, LUA_GCCOUNT, 0);
        const int userdata_kb = lua_gc(L, LUA_GCXRUDATABYTES, 0) >> 10;
        adaptive_budget.observe(elapsed_us, debt_kb, heap_kb, userdata_kb);
        if (g_bEnableStatGather && Device.LuaGCCount == 1 &&
            (!last_adaptive_report || t0 - last_adaptive_report >= CPU::qpc_freq))
        {
            Msg("* [Lua GC adaptive] requested %.3f ms, actual %.3f ms, heap %d KB, userdata %d KB, debt %d KB",
                slice_us / 1000.f, elapsed_us / 1000.f, heap_kb, userdata_kb, debt_kb);
            last_adaptive_report = t0;
        }
        if (result == 1)
            lua_gc_cycle_log(L);
        return result > 0 ? 1 : 0;
    }
    if (psLua_GCWorkerSliceUs)
    {
        const int result = lua_gc(L, LUA_GCXRTIMEDSTEP, psLua_GCWorkerSliceUs);
        if (result == 1)
            lua_gc_cycle_log(L);
        return result > 0 ? 1 : 0;
    }
    const u64 until = CPU::QPC() + CPU::qpc_freq / 2000;
    do
    {
        const int res = lua_gc(L, LUA_GCXRSTEP, 4);
        if (res == 2)
            return 1; // the finalizers wait for the main thread (lua_gc_finalize_step)
        if (res == 1)
        {
            lua_gc_cycle_log(L); // a cycle without finalizers
            return 1;
        }
    } while (CPU::QPC() < until);
    return 0;
}
void CLevel::LuaGCDebug()
{
    lua_State* L = ai().script_engine().lua();
    const int heap_kb = lua_gc(L, LUA_GCCOUNT, 0);
    const int heap_bytes = lua_gc(L, LUA_GCCOUNTB, 0);
    const int debt_kb = lua_gc(L, LUA_GCXRDEBTKB, 0);
    const int due = lua_gc(L, LUA_GCXRDUE, 90);
    Msg("[Lua GC] heap=%d KB + %d B, debt=%d KB, due_at_90%%=%d, frame_gc_calls=%d",
        heap_kb, heap_bytes, debt_kb, due, Device.LuaGCCount);
}

#ifdef DEBUG_PRECISE_PATH
void test_precise_path();
#endif

#ifdef DEBUG
extern Flags32 dbg_net_Draw_Flags;
#endif

extern void draw_wnds_rects();
extern bool use_reshade;
extern void render_reshade_effects();

extern int ps_r4_hdr10_pda; // NOTE: this is a hack to avoid double HDR tonemapping the PDA

void CLevel::OnRender()
{
	Device.dwViewport++; // pip advance the per-viewport cache key once per frame (keeps non-R4 invalidating)
	// PDA
	if (game && CurrentGameUI() && &CurrentGameUI()->GetPdaMenu() != nullptr)
	{
		CUIPdaWnd* pda = &CurrentGameUI()->GetPdaMenu();
		if (psActorFlags.test(AF_3D_PDA) && pda->IsShown() && Render->BeginPdaUI())
		{
			ps_r4_hdr10_pda = 1; // !!! HACK !!!

			pda->Draw();
			CUICursor* cursor = &UI().GetUICursor();

			if (cursor)
			{
				static bool need_reset;
				bool is_top = CurrentGameUI()->TopInputReceiver() == pda;

				if (pda->IsEnabled() && is_top && !Console->bVisible)
				{
					if (need_reset)
					{
						need_reset = false;
						pda->ResetCursor();
					}

					Frect &pda_border = pda->m_cursor_box;
					Fvector2 cursor_pos = cursor->GetCursorPosition();

					if (!pda_border.in(cursor_pos))
					{
						clamp(cursor_pos.x, pda_border.left, pda_border.right);
						clamp(cursor_pos.y, pda_border.top, pda_border.bottom);
						cursor->SetUICursorPosition(cursor_pos);
					}

					Fvector2 cursor_pos_dif;
					cursor_pos_dif.set(cursor_pos);
					cursor_pos_dif.sub(pda->last_cursor_pos);
					pda->last_cursor_pos.set(cursor_pos);
					pda->MouseMovement(cursor_pos_dif.x, cursor_pos_dif.y);
				}
				else
					need_reset = true;

				if (is_top)
					cursor->OnRender();
			}
			Render->EndPdaUI();

			ps_r4_hdr10_pda = 0;
		}

		if (Actor() && Actor()->m_bDelayDrawPickupItems)
		{
			Actor()->m_bDelayDrawPickupItems = false;
			Actor()->DrawPickupItems();
		}
	}

	inherited::OnRender();
	if (!game)
		return;
	Game().OnRender();
	BulletManager().Render();

	if (!Device.true_pip_on && Device.m_SecondViewport.IsSVPFrame())
		Render->RenderToTarget(Render->rtSVP);

	if (use_reshade)
		render_reshade_effects();

	HUD().RenderUI();

	ScriptDebugRender();

#ifdef DEBUG
    draw_wnds_rects();
    physics_world()->OnRender();
#endif
#ifdef DEBUG
    if (ai().get_level_graph())
        ai().level_graph().render();
#ifdef DEBUG_PRECISE_PATH
    test_precise_path();
#endif
    CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(Level().CurrentEntity());
    if (stalker)
        stalker->OnRender();
    if (bDebug)
    {
        for (u32 I = 0; I < Level().Objects.o_count(); I++)
        {
            CObject* _O = Level().Objects.o_get_by_iterator(I);
            CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(_O);
            if (stalker)
                stalker->OnRender();
            CCustomMonster* monster = smart_cast<CCustomMonster*>(_O);
            if (monster)
                monster->OnRender();
            CPhysicObject* physic_object = smart_cast<CPhysicObject*>(_O);
            if (physic_object)
                physic_object->OnRender();
            CSpaceRestrictor* space_restrictor = smart_cast<CSpaceRestrictor*>(_O);
            if (space_restrictor)
                space_restrictor->OnRender();
            CClimableObject* climable = smart_cast<CClimableObject*>(_O);
            if (climable)
                climable->OnRender();
            CTeamBaseZone* team_base_zone = smart_cast<CTeamBaseZone*>(_O);
            if (team_base_zone)
                team_base_zone->OnRender();
            if (GameID() != eGameIDSingle)
            {
                CInventoryItem* pIItem = smart_cast<CInventoryItem*>(_O);
                if (pIItem)
                    pIItem->OnRender();
            }
            if (dbg_net_Draw_Flags.test(dbg_draw_skeleton)) //draw skeleton
            {
                CGameObject* pGO = smart_cast<CGameObject*>	(_O);
                if (pGO && pGO != Level().CurrentViewEntity() && !pGO->H_Parent())
                {
                    if (pGO->Position().distance_to_sqr(Device.vCameraPosition) < 400.0f)
                    {
                        pGO->dbg_DrawSkeleton();
                    }
                }
            }
        }
        //  [7/5/2005]
        if (Server && Server->game) Server->game->OnRender();
        //  [7/5/2005]
        ObjectSpace.dbgRender();
        UI().Font().pFontStat->OutSet(170, 630);
        UI().Font().pFontStat->SetHeight(16.0f);
        UI().Font().pFontStat->SetColor(0xffff0000);
        if (Server)
            UI().Font().pFontStat->OutNext("Client Objects:      [%d]", Server->GetEntitiesNum());
        UI().Font().pFontStat->OutNext("Server Objects:      [%d]", Objects.o_count());
        UI().Font().pFontStat->OutNext("Interpolation Steps: [%d]", Level().GetInterpolationSteps());
        if (Server)
        {
            UI().Font().pFontStat->OutNext("Server updates size: [%d]", Server->GetLastUpdatesSize());
        }
        UI().Font().pFontStat->SetHeight(8.0f);
    }
#endif
	debug_renderer().render();
#ifdef DEBUG
    if (bDebug)
    {
        DBG().draw_object_info();
        DBG().draw_text();
        DBG().draw_level_info();
    }
    DBG().draw_debug_text();
    if (psAI_Flags.is(aiVision))
    {
        for (u32 I = 0; I < Level().Objects.o_count(); I++)
        {
            CObject* object = Objects.o_get_by_iterator(I);
            CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(object);
            if (!stalker)
                continue;
            stalker->dbg_draw_vision();
        }
    }

    if (psAI_Flags.test(aiDrawVisibilityRays))
    {
        for (u32 I = 0; I < Level().Objects.o_count(); I++)
        {
            CObject* object = Objects.o_get_by_iterator(I);
            CAI_Stalker* stalker = smart_cast<CAI_Stalker*>(object);
            if (!stalker)
                continue;
            stalker->dbg_draw_visibility_rays();
        }
    }
#endif
}

void CLevel::ScriptDebugRender()
{
	if (!m_debug_render_queue.size())
		return;

	bool hasVisibleObj = false;
	auto it = m_debug_render_queue.begin();
	auto it_e = m_debug_render_queue.end();
	for (; it != it_e; ++it)
	{
		DBG_ScriptObject* obj = (*it).second;
		if (obj->m_visible) {
			hasVisibleObj = true;
			obj->Render();
		}
	}

	// demonized: fix of showing console window when there are no visible gizmos 
	if (hasVisibleObj)
		DRender->OnFrameEnd();
}

script_attachment* CLevel::add_attachment(LPCSTR name, script_attachment* att)
{
	R_ASSERT(att);
	remove_child(name, true);
	m_script_attachments.emplace(mk_pair(name, att));
	return att;
}

script_attachment* CLevel::get_attachment(LPCSTR name)
{
	if (m_script_attachments.size())
	{
		auto& att = m_script_attachments.find(name);
		if (att != m_script_attachments.end())
			return att->second;
	}

	return nullptr;
}

void CLevel::remove_child(LPCSTR name, bool destroy)
{
	script_attachment* attachment = get_attachment(name);
	if (!attachment)
		return;

	if (destroy)
		xr_delete(attachment);

	m_script_attachments.erase(name);
}

void CLevel::remove_attachment(script_attachment* child)
{
	if (!child) return;
	if (m_script_attachments.size())
	{
		script_attachment* attachment = get_attachment(child->GetName());
		if (!attachment || attachment != child)
			return;

		remove_child(child->GetName(), true);
	}
}

void CLevel::iterate_attachments(::luabind::functor<bool> functor)
{
	if (!m_script_attachments.size())
		return;

	for (auto& pair : m_script_attachments)
		if (functor(pair.first.c_str(), pair.second) == true)
			return;
}

void CLevel::OnEvent(EVENT E, u64 P1, u64 /**P2/**/)
{
	if (E == eEntitySpawn)
	{
		char Name[128];
		Name[0] = 0;
		sscanf(LPCSTR(P1), "%s", Name);
		Level().g_cl_Spawn(Name, 0xff, M_SPAWN_OBJECT_LOCAL, Fvector().set(0, 0, 0));
	}
	else if (E == eChangeRP && P1)
	{
	}
	else if (E == eDemoPlay && P1)
	{
		char* name = (char*)P1;
		string_path RealName;
		xr_strcpy(RealName, name);
		xr_strcat(RealName, ".xrdemo");
		Cameras().AddCamEffector(xr_new<CDemoPlay>(RealName, 1.3f, 0));
	}
	else if (E == eChangeTrack && P1)
	{
		// int id = atoi((char*)P1);
		// Environment->Music_Play(id);
	}
	else if (E == eEnvironment)
	{
		// int id=0; float s=1;
		// sscanf((char*)P1,"%d,%f",&id,&s);
		// Environment->set_EnvMode(id,s);
	}
}

void CLevel::AddObject_To_Objects4CrPr(CGameObject* pObj)
{
	if (!pObj)
		return;
	for (CGameObject* obj : pObjects4CrPr)
	{
		if (obj == pObj)
			return;
	}
	pObjects4CrPr.push_back(pObj);
}

void CLevel::AddActor_To_Actors4CrPr(CGameObject* pActor)
{
	if (!pActor)
		return;
	if (!smart_cast<CActor*>(pActor)) return;
	for (CGameObject* act : pActors4CrPr)
	{
		if (act == pActor)
			return;
	}
	pActors4CrPr.push_back(pActor);
}

void CLevel::RemoveObject_From_4CrPr(CGameObject* pObj)
{
	if (!pObj)
		return;
	auto objIt = std::find(pObjects4CrPr.begin(), pObjects4CrPr.end(), pObj);
	if (objIt != pObjects4CrPr.end())
	{
		pObjects4CrPr.erase(objIt);
	}
	auto aIt = std::find(pActors4CrPr.begin(), pActors4CrPr.end(), pObj);
	if (aIt != pActors4CrPr.end())
	{
		pActors4CrPr.erase(aIt);
	}
}

void CLevel::make_NetCorrectionPrediction()
{
	m_bNeed_CrPr = false;
	m_bIn_CrPr = true;
	u64 NumPhSteps = physics_world()->StepsNum();
	physics_world()->StepsNum() -= m_dwNumSteps;
	if (ph_console::g_bDebugDumpPhysicsStep && m_dwNumSteps > 10)
	{
		Msg("!!!TOO MANY PHYSICS STEPS FOR CORRECTION PREDICTION = %d !!!", m_dwNumSteps);
		m_dwNumSteps = 10;
	}
	physics_world()->Freeze();
	//setting UpdateData and determining number of PH steps from last received update
	for (CGameObject* obj : pObjects4CrPr)
	{
		if (!obj)
			continue;
		obj->PH_B_CrPr();
	}
	//first prediction from "delivered" to "real current" position
	//making enought PH steps to calculate current objects position based on their updated state
	for (u32 i = 0; i < m_dwNumSteps; i++)
	{
		physics_world()->Step();

		for (CGameObject* act : pActors4CrPr)
		{
			if (!act || act->CrPr_IsActivated())
				continue;
			act->PH_B_CrPr();
		}
	}
	for (CGameObject* obj : pObjects4CrPr)
	{
		if (!obj)
			continue;
		obj->PH_I_CrPr();
	}
	if (!InterpolationDisabled())
	{
		for (u32 i = 0; i < lvInterpSteps; i++) //second prediction "real current" to "future" position
		{
			physics_world()->Step();
		}
		for (CGameObject* obj : pObjects4CrPr)
		{
			if (!obj)
				continue;
			obj->PH_A_CrPr();
		}
	}
	physics_world()->UnFreeze();
	physics_world()->StepsNum() = NumPhSteps;
	m_dwNumSteps = 0;
	m_bIn_CrPr = false;
	pObjects4CrPr.clear();
	pActors4CrPr.clear();
}

u32 CLevel::GetInterpolationSteps()
{
	return lvInterpSteps;
}

void CLevel::UpdateDeltaUpd(u32 LastTime)
{
	u32 CurrentDelta = LastTime - m_dwLastNetUpdateTime;
	if (CurrentDelta < m_dwDeltaUpdate)
		CurrentDelta = iFloor(float(m_dwDeltaUpdate * 10 + CurrentDelta) / 11);
	m_dwLastNetUpdateTime = LastTime;
	m_dwDeltaUpdate = CurrentDelta;
	if (0 == g_cl_lvInterp)
		ReculcInterpolationSteps();
	else if (g_cl_lvInterp > 0)
	{
		lvInterpSteps = iCeil(g_cl_lvInterp / fixed_step);
	}
}

void CLevel::ReculcInterpolationSteps()
{
	lvInterpSteps = iFloor(float(m_dwDeltaUpdate) / (fixed_step * 1000));
	if (lvInterpSteps > 60)
		lvInterpSteps = 60;
	if (lvInterpSteps < 3)
		lvInterpSteps = 3;
}

bool CLevel::InterpolationDisabled()
{
	return g_cl_lvInterp < 0;
}

void CLevel::SetNumCrSteps(u32 NumSteps)
{
	m_bNeed_CrPr = true;
	if (m_dwNumSteps > NumSteps)
		return;
	m_dwNumSteps = NumSteps;
	if (m_dwNumSteps > 1000000)
	{
		VERIFY(0);
	}
}

ALife::_TIME_ID CLevel::GetStartGameTime()
{
	return (game->GetStartGameTime());
}

ALife::_TIME_ID CLevel::GetGameTime()
{
	return (game->GetGameTime());
}

ALife::_TIME_ID CLevel::GetEnvironmentGameTime()
{
	return (game->GetEnvironmentGameTime());
}

u8 CLevel::GetDayTime()
{
	u32 dummy32, hours;
	GetGameDateTime(dummy32, dummy32, dummy32, hours, dummy32, dummy32, dummy32);
	VERIFY(hours < 256);
	return u8(hours);
}

float CLevel::GetGameDayTimeSec()
{
	return (float(s64(GetGameTime() % (24 * 60 * 60 * 1000))) / 1000.f);
}

u32 CLevel::GetGameDayTimeMS()
{
	return (u32(s64(GetGameTime() % (24 * 60 * 60 * 1000))));
}

float CLevel::GetEnvironmentGameDayTimeSec()
{
	return (float(s64(GetEnvironmentGameTime() % (24 * 60 * 60 * 1000))) / 1000.f);
}

void CLevel::GetGameDateTime(u32& year, u32& month, u32& day, u32& hours, u32& mins, u32& secs, u32& milisecs)
{
	split_time(GetGameTime(), year, month, day, hours, mins, secs, milisecs);
}

float CLevel::GetGameTimeFactor()
{
	return (game ? game->GetGameTimeFactor() : 1.0f);
}

void CLevel::SetGameTimeFactor(const float fTimeFactor)
{
	game->SetGameTimeFactor(fTimeFactor);
}

void CLevel::SetGameTimeFactor(ALife::_TIME_ID GameTime, const float fTimeFactor)
{
	game->SetGameTimeFactor(GameTime, fTimeFactor);
}

void CLevel::SetEnvironmentGameTimeFactor(u64 const& GameTime, float const& fTimeFactor)
{
	if (!game)
		return;
	game->SetEnvironmentGameTimeFactor(GameTime, fTimeFactor);
}

bool CLevel::IsServer()
{
	if (!Server || IsDemoPlayStarted())
		return false;
	return true;
}

bool CLevel::IsClient()
{
	if (IsDemoPlayStarted())
		return true;
	if (Server)
		return false;
	return true;
}

void CLevel::OnAlifeSimulatorUnLoaded()
{
	MapManager().ResetStorage();
	GameTaskManager().ResetStorage();
	delete_data(m_debug_render_queue);
}

void CLevel::OnAlifeSimulatorLoaded()
{
	MapManager().ResetStorage();
	GameTaskManager().ResetStorage();
	delete_data(m_debug_render_queue);
}

void CLevel::OnSessionTerminate(LPCSTR reason)
{
	MainMenu()->OnSessionTerminate(reason);
}

u32 GameID()
{
	return Game().Type();
}

CZoneList* CLevel::create_hud_zones_list()
{
	hud_zones_list = xr_new<CZoneList>();
	hud_zones_list->clear();
	return hud_zones_list;
}

bool CZoneList::feel_touch_contact(CObject* O)
{
	TypesMapIt it = m_TypesMap.find(O->cNameSect());
	bool res = (it != m_TypesMap.end());
	CCustomZone* pZone = smart_cast<CCustomZone*>(O);
	if (pZone && !pZone->IsEnabled())
	{
		res = false;
	}
	return res;
}

CZoneList::CZoneList()
{
}

CZoneList::~CZoneList()
{
	clear();
	destroy();
}
