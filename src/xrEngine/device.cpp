#include "stdafx.h"
#include "../xrCDB/frustum.h"
#include "xr_ioconsole.h"
#include "xr_input.h"
#include "../xrCore/profiler.h"
#include "../xrCore/crash_report.h"

#pragma warning(disable:4995)
// mmsystem.h
#define MMNOSOUND
#define MMNOMIDI
#define MMNOAUX
#define MMNOMIXER
#define MMNOJOY
#include <mmsystem.h>
// d3dx9.h
#include <d3dx9.h>
#pragma warning(default:4995)

#include "x_ray.h"
#include "discord\discord.h"
#include "render.h"
#include "renderdoc_integration.h"
#include <chrono>

// must be defined before include of FS_impl.h
#define INCLUDE_FROM_ENGINE
#include "../xrCore/FS_impl.h"

#ifdef INGAME_EDITOR
# include "../include/editor/ide.hpp"
# include "engine_impl.hpp"
#endif // #ifdef INGAME_EDITOR

#include "xrSash.h"
#include "igame_persistent.h"
#include "shader_bus.h"

#include "CustomHUD.h"
#include "EngineThreading.h"
#include "../xrGame/script_sound_deferred.h" // coop: release collected sounds at the task joins
#include "cursor_policy.h" // Anomaly Coop: free cursor in windowed menus
#include "../xrCoop/coop_continual_clock.h" // Anomaly Coop
#include "../xrCoop/coop_device_rules.h" // Anomaly Coop: the pause at the start honours g_always_active
#include "../xrCoop/coop_device_stalls.h" // coop: the lines of a main thread that stands still in the device's work
#include "IGame_Level.h"

extern u32 g_screenmode; // Anomaly Coop: used by the pause at the start (End)

#include "Rain.h"
#include "remote_console.h"
#include "../Layers/xrRender/svp_console.h"

#pragma comment( lib, "d3dx9.lib" )

ENGINE_API CRenderDevice Device;
ENGINE_API bool g_svp_keep_main_prev = false;
ENGINE_API bool g_stats_gather_timers = false;
// stat_frame_pacing: window messages handled since the last frame and the time in the message loop (PeekMessage included:
// Wine runs the low-level mouse hook that feeds DirectInput inside it), and the mouse events DirectInput gave the frame
ENGINE_API float g_msg_loop_ms = 0.f;
ENGINE_API u32 g_msg_loop_count = 0;
ENGINE_API u32 g_mouse_events = 0;
// stat_frame_pacing: the frame's input step: keyboard read, mouse update (read and the game's handling), DirectInput mouse read
ENGINE_API float g_input_kb_ms = 0.f;
ENGINE_API float g_input_mouse_ms = 0.f;
ENGINE_API float g_input_mouse_read_ms = 0.f;
ENGINE_API float g_mt_ms[mt_t_count] = {};
ENGINE_API CLoadScreenRenderer load_screen_renderer;
ENGINE_API CRenderDevice* DevicePtr = nullptr;

ENGINE_API xr_atomic_bool g_bRendering = false;
extern ENGINE_API float psHUD_FOV;

BOOL g_bLoaded = FALSE;
ref_light precache_light = 0;

BOOL mt_calc_bones = TRUE;
ENGINE_API int g_dbg_freeze = 0; // dbg_freeze (FrameMove)
// dbg_freeze over a device reset (vid_restart): its precache frames turn the camera around, and with no time passing
// no object updates to set it back (only the sky drew). The camera is kept at the reset and put back after them
namespace
{
	struct FrozenCamera
	{
		bool valid = false;
		Fvector position, direction, top, right;
		Fmatrix view, view_hud, view_cam, project, project_hud, project_cam;
		Fmatrix view_prev, view_hud_prev, view_cam_prev, project_prev, project_hud_prev, project_cam_prev;
		float fov, aspect;
	} s_frozen_camera;
}

void dbg_freeze_camera_keep()
{
	FrozenCamera& c = s_frozen_camera;
	c.valid = g_dbg_freeze != 0;
	if (!c.valid)
		return;
	c.position = Device.vCameraPosition; c.direction = Device.vCameraDirection;
	c.top = Device.vCameraTop; c.right = Device.vCameraRight;
	c.view = Device.mView; c.view_hud = Device.mViewHud; c.view_cam = Device.mViewCam;
	c.project = Device.mProject; c.project_hud = Device.mProjectHud; c.project_cam = Device.mProjectCam;
	c.view_prev = Device.mView_prev; c.view_hud_prev = Device.mViewHud_prev; c.view_cam_prev = Device.mViewCam_prev;
	c.project_prev = Device.mProject_prev; c.project_hud_prev = Device.mProjectHud_prev;
	c.project_cam_prev = Device.mProjectCam_prev;
	c.fov = Device.fFOV; c.aspect = Device.fASPECT;
}

static void dbg_freeze_camera_restore()
{
	FrozenCamera& c = s_frozen_camera;
	if (!c.valid)
		return;
	c.valid = false;
	if (!g_dbg_freeze)
		return;
	Device.vCameraPosition = c.position; Device.vCameraDirection = c.direction;
	Device.vCameraTop = c.top; Device.vCameraRight = c.right;
	Device.mView = c.view; Device.mViewHud = c.view_hud; Device.mViewCam = c.view_cam;
	Device.mProject = c.project; Device.mProjectHud = c.project_hud; Device.mProjectCam = c.project_cam;
	Device.mView_prev = c.view_prev; Device.mViewHud_prev = c.view_hud_prev; Device.mViewCam_prev = c.view_cam_prev;
	Device.mProject_prev = c.project_prev; Device.mProjectHud_prev = c.project_hud_prev;
	Device.mProjectCam_prev = c.project_cam_prev;
	Device.fFOV = c.fov; Device.fASPECT = c.aspect;
}
BOOL mt_calc_bones_parallel = TRUE; // the bones of the models in view on all cores (EngineThreading.cpp)
BOOL psLua_ParallelGC = TRUE;
BOOL psLua_ParallelGC_debug = FALSE;

extern discord::Core* discord_core;
extern bool use_discord;

extern Fvector4 ps_ssfx_grass_interactive;

#ifdef ECO_RENDER
std::chrono::high_resolution_clock::time_point tlastf = std::chrono::high_resolution_clock::now(), tcurrentf = std::
	                                               chrono::high_resolution_clock::now();
std::chrono::duration<float> time_span;
ENGINE_API float refresh_rate = 0;
#endif // ECO_RENDER


BOOL CRenderDevice::Begin()
{
	PROF_EVENT("Render: Begin");

#ifndef DEDICATED_SERVER
	if (g_dedicated_server)
		return FALSE; // Anomaly Coop: a map server draws nothing: no seqRender, no End, no Present, no device state to ask

	switch (m_pRender->GetDeviceState())
	{
	case IRenderDeviceRender::dsOK:
		break;

	case IRenderDeviceRender::dsLost:
		// If the device was lost, do not render until we get it back
		Sleep(33);
		return FALSE;
		break;

	case IRenderDeviceRender::dsNeedReset:
		// Check if the device is ready to be reset
		Reset();
		break;

	default:
		R_ASSERT(0);
	}

	m_pRender->Begin();

	FPU::m24r();
	g_bRendering = true;
#endif
	return TRUE;
}

void CRenderDevice::Clear()
{
	m_pRender->Clear();
}

extern void CheckPrivilegySlowdown();


void CRenderDevice::End(void)
{
	PROF_EVENT("Render: End");

#ifndef DEDICATED_SERVER


#ifdef INGAME_EDITOR
    bool load_finished = false;
#endif // #ifdef INGAME_EDITOR
	if (dwPrecacheFrame)
	{
		::Sound->set_master_volume(0.f);
		dwPrecacheFrame--;

		if (!dwPrecacheFrame)
		{
#ifdef INGAME_EDITOR
            load_finished = true;
#endif // #ifdef INGAME_EDITOR

			m_pRender->updateGamma();
			dbg_freeze_camera_restore();

			if (precache_light)
			{
				precache_light->set_active(false);
				precache_light.destroy();
			}
			::Sound->set_master_volume(1.f);

			m_pRender->ResourcesDestroyNecessaryTextures();

			Msg("* [x-ray]: Handled Necessary Textures Destruction");
			Memory.mem_compact();
#if XRCORE_PROFILER == PROFILER_NONE
			if (xr_prof::total_capture_active()) // stat_next_load
				xr_prof::stop_capture();
#endif
			//Msg("* MEMORY USAGE: %lld K", Memory.mem_usage() / 1024);
			//Msg("* End of synchronization A[%d] R[%d]", b_is_Active, b_is_Ready);

#ifdef FIND_CHUNK_BENCHMARK_ENABLE
            g_find_chunk_counter.flush();
#endif // FIND_CHUNK_BENCHMARK_ENABLE

			CheckPrivilegySlowdown();

			if (g_pGamePersistent->GameType() == 1) //haCk
			{
				WINDOWINFO wi;
				GetWindowInfo(m_hWnd, &wi);
				// Anomaly Coop: g_always_active keeps it running here as in OnWM_Activate (b57j sp_smoke, coop_device_rules.h)
				if (coop::device::pauses_at_start(true, wi.dwWindowStatus == WS_ACTIVECAPTION, psDeviceFlags2.test(rsAlwaysActive) != 0,
				        static_cast<int>(g_screenmode)))
					Pause(TRUE, TRUE, TRUE, "application start");
			}
		}
	}

	g_bRendering = false;
	// end scene
	// Present goes here, so call OA Frame end.
	if (g_SASH.IsBenchmarkRunning())
		g_SASH.DisplayFrame(Device.fTimeGlobal);
	m_pRender->End();

# ifdef INGAME_EDITOR
    if (load_finished && m_editor)
        m_editor->on_load_finished();
# endif // #ifdef INGAME_EDITOR
#endif
}

void CRenderDevice::PreCache(u32 amount, bool b_draw_loadscreen, bool b_wait_user_input)
{
#ifdef DEDICATED_SERVER
    amount = 0;
#else
	if (m_pRender->GetForceGPU_REF() || g_dedicated_server) // Anomaly Coop: End() counts these frames down, a map server has no End()
		amount = 0;
#endif

	dwPrecacheFrame = dwPrecacheTotal = amount;
	if (amount && !precache_light && g_pGameLevel && g_loading_events.empty())
	{
		precache_light = ::Render->light_create();
		precache_light->set_shadow(false);
		precache_light->set_position(vCameraPosition);
		precache_light->set_color(255, 255, 255);
		precache_light->set_range(5.0f);
		precache_light->set_active(true);
	}

	if (amount && b_draw_loadscreen && !load_screen_renderer.b_registered)
	{
		load_screen_renderer.start(b_wait_user_input);
	}
}

int g_svDedicateServerUpdateReate = 100;

ENGINE_API xr_list<LOADING_EVENT> g_loading_events;

extern bool IsMainMenuActive(); //ECO_RENDER add

static HMONITOR g_StartupMonitor = NULL;

#include "MonitorList.h"

static void InitMonitor()
{
	if (g_StartupMonitor)
		return;

	HMONITOR chosen = ResolveSelectedMonitor();
	if (chosen)
	{
		MONITORINFO mi;
		mi.cbSize = sizeof(mi);
		if (GetMonitorInfoA(chosen, &mi))
		{
			g_StartupMonitor = chosen;
			return;
		}
		Msg("! vid_monitor: resolved handle is invalid, using Auto");
	}

	g_StartupMonitor = ResolveAutoStartupMonitor(g_screenmode == 2, psCurrentVidMode[0], psCurrentVidMode[1]);
}

ENGINE_API void ResetStartupMonitor()
{
	g_StartupMonitor = NULL;
}

ENGINE_API void SetStartupMonitor(HMONITOR h)
{
	g_StartupMonitor = h;
}

ENGINE_API HMONITOR GetStartupMonitor()
{
	InitMonitor();
	return g_StartupMonitor;
}

void GetMonitorResolution(u32& horizontal, u32& vertical)
{
	InitMonitor();

	MONITORINFO mi;
	mi.cbSize = sizeof(mi);
	if (GetMonitorInfoA(g_StartupMonitor, &mi))
	{
		horizontal = mi.rcMonitor.right - mi.rcMonitor.left;
		vertical = mi.rcMonitor.bottom - mi.rcMonitor.top;
	}
	else
	{
		RECT desktop;
		const HWND hDesktop = GetDesktopWindow();
		GetWindowRect(hDesktop, &desktop);
		horizontal = desktop.right - desktop.left;
		vertical = desktop.bottom - desktop.top;
	}
}

void GetMonitorPosition(int& x, int& y)
{
	InitMonitor();

	MONITORINFO mi;
	mi.cbSize = sizeof(mi);
	if (GetMonitorInfoA(g_StartupMonitor, &mi))
	{
		x = mi.rcMonitor.left;
		y = mi.rcMonitor.top;
	}
	else
	{
		x = 0;
		y = 0;
	}
}

float GetMonitorRefresh()
{
	DEVMODE lpDevMode;
	memset(&lpDevMode, 0, sizeof(DEVMODE));
	lpDevMode.dmSize = sizeof(DEVMODE);
	lpDevMode.dmDriverExtra = 0;

	if (EnumDisplaySettings(NULL, ENUM_CURRENT_SETTINGS, &lpDevMode) == 0)
	{
		return 1.f / 60.f;
	}
	else
		return 1.f / lpDevMode.dmDisplayFrequency;
}

extern int ps_framelimiter;
extern int ps_frame_time_smoothing; // xr_ioc_cmd.cpp
extern u32 g_screenmode;
extern int g_free_cursor; // Anomaly Coop: console g_free_cursor 0/1 (xr_ioc_cmd.cpp)

CTimer FreezeTimer;
// coop: the freeze watcher's two lines (coop_device_stalls.h): a stretch without a pass of the main loop, told once at the stock
// limit by mt_FreezeThread, and its end, told by the pass that ends it (on_idle).
static coop::device::FrameWatch g_coop_frames;

// coop: a line coop_device_stalls.h made, if it made one
static void coop_tell(const coop::device::Text& line)
{
	if (line)
		Msg("%s", line.text);
}

void mt_FreezeThread(void *ptr) {
	float freezetime = 0.f;
	float repeatcheck = 500.f;

	while (true)
	{
		PROF_EVENT();

		if (g_loading_events.size())
			freezetime = 25000.0f;
		else
			freezetime = 5000.0f;

		repeatcheck = 500.f;

		START_PROFILE("Check timer");
		coop_tell(g_coop_frames.stalled(coop::device::steady_ms(), u32(freezetime))); // coop: once per stretch, before the flush writes it out
		if (FreezeTimer.GetElapsed_sec()*1000.f > freezetime)
		{
			xrLogger::FlushLog();
			repeatcheck = 5000.f;
		}
		STOP_PROFILE;

		Sleep(repeatcheck);
	}
}

void CRenderDevice::on_idle()
{
	crash_report::beat(); // the hang watchdog: the main loop goes on (remote_console.h)

	FreezeTimer.Start();
	coop_tell(g_coop_frames.began(coop::device::steady_ms())); // coop: the end of a stretch the freeze watcher told of, with its length

	if (!b_is_Ready)
	{
		Sleep(100);
		return;
	}

	remote_console::update();

	PROF_FRAME("Main Thread");

#ifndef DEDICATED_SERVER
	// The frame starts (input, game logic, render) when the display queue has room (r4_swap_wait), and for a game
	// frame just in time for the GPU (r4_frame_jit); the loading screen never sleeps
	m_pRender->WaitFrame(g_loading_events.empty() && !dwPrecacheFrame);
#endif
	for (float& ms : g_mt_ms) // the frame pacing took the last frame's
		ms = 0.f;

	const u32 FrameStartTime = timeGetTime();

	START_PROFILE("Set stat gathering");
	if (psDeviceFlags.test(rsStatistic) || g_stats_gather_timers)
		g_bEnableStatGather = TRUE;
	else g_bEnableStatGather = FALSE;
	STOP_PROFILE;

	if (g_loading_events.size())
	{
		{
			PROF_EVENT("Loading...");
			if (g_loading_events.front()())
				g_loading_events.pop_front();
		}
		PROF_EVENT("LoadDraw");
		pApp->LoadDraw();
		return;
	}

	if (!Device.dwPrecacheFrame && !g_SASH.IsBenchmarkRunning() && g_bLoaded)
	{
		PROF_EVENT("Start xrSASH Benchmark");
		g_SASH.StartBenchmark();
	}

	if (Device.ModelDefferClear)
	{
		Device.ModelDefferClear();
	}

	{
		PROF_EVENT("seqParallelBeforRender");
		xrCriticalSectionGuard guard(&Device.seqParallelBeforRenderCS);

		// A callback invoked here can destroy an object that owns a particle
		// group, and PS::CParticleGroup::SItem::~SItem cancels its own pending
		// entry in this very vector. That cancellation clears the entry in
		// place instead of erasing it, so the vector never changes size while
		// we walk it. Skip the cleared entries; the clear() below drops them.
		// Index by position and copy each delegate before invoking it, so an
		// entry appended by a callback is still handled safely.
		for (size_t it = 0; it < Device.seqParallelBeforRender.size(); ++it)
		{
			auto Callback = Device.seqParallelBeforRender[it];
			if (Callback)
				Callback();
		}

		Device.seqParallelBeforRender.clear();
	}

	FrameMove();

    if (g_pGamePersistent != nullptr)
    {
        PROF_EVENT("Update Particles");
        g_pGamePersistent->UpdateParticles();
    }
    secondary_tasks.run(&XRay::Engine::PreRenderThread);

	// Precache
	if (dwPrecacheFrame)
	{
		PROF_EVENT("Precache frame");
		float factor = float(dwPrecacheFrame) / float(dwPrecacheTotal);
		float angle = PI_MUL_2 * factor;
		vCameraDirection.set(_sin(angle), 0, _cos(angle));
		vCameraDirection.normalize();
		vCameraTop.set(0, 1, 0);
		vCameraRight.crossproduct(vCameraTop, vCameraDirection);

		mView.build_camera_dir(vCameraPosition, vCameraDirection, vCameraTop);
	}

	// Matrices
	START_PROFILE("Matrices");
	mFullTransform.mul(mProject, mView);
	mFullTransformHud.mul(mProjectHud, mView);
	mFullTransformCam.mul(mProjectCam, mView);
	m_pRender->SetCacheXform(mView, mProject);

	// advance per-viewport history and store the main camera in slot 0
	// slot 1 = SVP, filled by svpCamera in the render layer
	Device.matrices_previous[0] = Device.matrices[0];
	Device.matrices_previous[1] = Device.matrices[1];
	Device.matrices[0].mView = mView;
	Device.matrices[0].mProject = mProject;
	Device.matrices[0].mProjectHud = mProjectHud;

	mViewHud_prev = mViewHud;
	mProjectHud_prev = mProjectHud;
	mFullTransformHud_prev = mFullTransformHud;
	mViewCam_prev = mViewCam;
	mProjectCam_prev = mProjectCam;
	mFullTransformCam_prev = mFullTransformCam;

	// Previous frame data -- 
	mView_prev = mView_saved;
	mProject_prev = mProject_saved;
	mFullTransform_prev = mFullTransform_saved; // Unused?

	m_pRender->SetCacheXform_prev(mView_prev, mProject_prev);

	// pip true hud fov renders the weapon at the scene perspective while fully aimed through a PiP scope
	extern int g_svp_hud_true_fov;
	const float hud_fov_deg = (g_svp_hud_true_fov && true_pip_on && m_SecondViewport.IsSVPActive()
		&& g_pGamePersistent && g_pGamePersistent->m_pGShaderConstants->hud_params.x > 0.999f) ? fFOV : psHUD_FOV * 83.f;
	mProjectHud.build_projection(deg2rad(hud_fov_deg), fASPECT, R_VIEWPORT_NEAR, g_pGamePersistent->Environment().CurrentEnv->far_plane);
	mProjectCam.build_projection(deg2rad(83.f), fASPECT, R_VIEWPORT_NEAR, g_pGamePersistent->Environment().CurrentEnv->far_plane);
	
	mViewHud.set(mView);
	mViewCam.set(mView);
	mFullTransformHud.mul(mProjectHud, mViewHud);
	mFullTransformCam.mul(mProjectCam, mViewCam);
	if (true_pip_on)
		Device.matrices[0].mProjectHud = mProjectHud;

	// Save previous frame grass benders data
	IGame_Persistent::grass_data& GData = g_pGamePersistent->grass_shader_data;

	GData.prev_pos[0].set(Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z, -1);
	GData.prev_dir[0].set(0.0f, -99.0f, 0.0f, 1.0f);

	for (int pBend = 1; pBend < _min(16, ps_ssfx_grass_interactive.y + 1); pBend++)
	{
		GData.prev_pos[pBend].set(GData.pos[pBend].x, GData.pos[pBend].y, GData.pos[pBend].z, GData.radius_curr[pBend]);
		GData.prev_dir[pBend].set(GData.dir[pBend].x, GData.dir[pBend].y, GData.dir[pBend].z, GData.str[pBend]);
	}

	// Save wind animation position
	wind_anim_prev = wind_anim_saved;
	wind_anim_saved = g_pGamePersistent->Environment().wind_anim;

	//RCache.set_xform_view ( mView );
	//RCache.set_xform_project ( mProject );
	D3DXMatrixInverse((D3DXMATRIX*)&mInvFullTransform, 0, (D3DXMATRIX*)&mFullTransform);

	vCameraPosition_saved = vCameraPosition;
	mFullTransform_saved = mFullTransform;
	// Only the matrices that become next frame's mView_prev/mProject_prev are held on 3D scope frames;
	// vCameraPosition_saved and mFullTransform_saved are this frame's camera for detail and culling threads
	if (!(g_svp_keep_main_prev && m_SecondViewport.IsSVPFrame()))
	{
		mView_saved = mView;
		mProject_saved = mProject;
	}

	// snapshot for the bones thread alone, a same-frame SetActive flip must not touch this copy
	vCameraPosition_bones = vCameraPosition;
	mFullTransform_bones = mFullTransform;

	STOP_PROFILE;

    // TODO: Try to move this upper
    secondary_tasks.run(&XRay::Engine::PreRenderPostTransformsThread);
	if (mt_calc_bones)
		secondary_tasks.run(&XRay::Engine::CalculateBonesThread);
	else
		XRay::Engine::CalculateBonesThread();

	Device.isRendering = true;
	Device.LuaGCDone = false;
	Device.LuaGCCount = 0;

	secondary_tasks.run(&XRay::Engine::GameThread);
	
#ifdef ECO_RENDER // ECO_RENDER START
	if (!g_dedicated_server && (Device.Paused() || IsMainMenuActive() || ps_framelimiter)) // Anomaly Coop: this one spins, a map server sleeps below
	{
		PROF_EVENT("Eco Render");

		if (refresh_rate == 0)
			refresh_rate = GetMonitorRefresh();

		float rr;

		if (ps_framelimiter)
			rr = 1.f / ps_framelimiter;
		else
			rr = refresh_rate;

		time_span = std::chrono::duration_cast<std::chrono::duration<float>>(tcurrentf - tlastf);
		while (time_span.count() < rr)
		{
			tcurrentf = std::chrono::high_resolution_clock::now();
			time_span = std::chrono::duration_cast<std::chrono::duration<float>>(tcurrentf - tlastf);
		}
		tlastf = std::chrono::high_resolution_clock::now();
	}
#endif // ECO_RENDER END

#ifndef DEDICATED_SERVER
	Statistic->RenderTOTAL_Real.FrameStart();
	Statistic->RenderTOTAL_Real.Begin();

	if (b_is_Active && Begin())
	{
		START_PROFILE("Process seqRender");
		seqRender.Process(rp_Render);
		STOP_PROFILE;

		if (psDeviceFlags.test(rsCameraPos) || psDeviceFlags.test(rsStatistic) || Statistic->errors.size())
		{
			PROF_EVENT("Draw statistics");
			Statistic->Show();
		}
		else if (g_stats_gather_timers)
			Statistic->UpdateTimers();

		End();
	}
	Statistic->RenderTOTAL_Real.End();
	Statistic->RenderTOTAL_Real.FrameEnd();
	Statistic->RenderTOTAL.accum = Statistic->RenderTOTAL_Real.accum;
#endif 
	Device.isRendering = false;

	// pip wall time of the secondary task join, read by the fps audit overlay
	{
		extern BOOL SchedulerLog;
		extern int ps_r__svp_stats;
		extern float svp_stats_join_ms;
		const bool timed = ps_r__svp_stats != 0;
		const bool scheduler_timed = SchedulerLog != FALSE;
		CTimer join_timer;
		if (timed) join_timer.Start();
		const u64 scheduler_wait_t0 = scheduler_timed ? CPU::QPC() : 0;
		PROF_EVENT("Wait for secondary tasks");
		mt_timed t(mt_t_wait);
		const u32 active_before_wait = secondary_tasks.active_count();
		secondary_tasks.wait();
		const u32 active_after_wait = secondary_tasks.active_count();
		if (timed) svp_stats_join_ms = join_timer.GetElapsed_ms_f();
		if (scheduler_timed)
		{
			const double wait_ms = double(CPU::QPC() - scheduler_wait_t0) * 1000.0 / double(CPU::qpc_freq);
			Msg("Scheduler: secondaryWaitMs[%.3f] secondaryActiveBefore[%u] secondaryActiveAfter[%u]",
			    wait_ms, active_before_wait, active_after_wait);
		}
	}
	script_sound_deferred::drain();

	if (psLua_ParallelGC_debug && psLua_ParallelGC && Device.LuaGCDebug)
	{
		Device.LuaGCDebug();
	}

	// Anomaly Coop: the work of the frame without the sleep, for coop_mapserver_stats. A map server keeps to 30 frames a second.
	const u32 FrameTime = timeGetTime() - FrameStartTime;
	frame_work.add(FrameTime);
	if (g_dedicated_server)
	{
		const u32 DSUpdateDelta = 1000 / g_svDedicateServerUpdateReate;
		if (FrameTime < DSUpdateDelta)
			Sleep(DSUpdateDelta - FrameTime);
	}
	if (!b_is_Active)
		Sleep(1);
}

#ifdef INGAME_EDITOR
void CRenderDevice::message_loop_editor()
{
    m_editor->run();
    m_editor_finalize(m_editor);
    xr_delete(m_engine);
}
#endif // #ifdef INGAME_EDITOR

void CRenderDevice::Screenshot()
{
	PROF_EVENT();
	Render->Screenshot();
}

void CRenderDevice::message_loop()
{
#ifdef INGAME_EDITOR
    if (editor())
    {
        message_loop_editor();
        return;
    }
#endif
	MSG msg;
	PeekMessage(&msg, NULL, 0U, 0U, PM_NOREMOVE);
	u64 loop_start = CPU::QPC();
	u32 handled = 0;
	while (msg.message != WM_QUIT)
	{
		if (PeekMessage(&msg, NULL, 0U, 0U, PM_REMOVE))
		{
			TranslateMessage(&msg);
			DispatchMessage(&msg);
			++handled;
			continue;
		}
		g_msg_loop_ms = float(double(CPU::QPC() - loop_start) * 1000.0 / double(CPU::qpc_freq));
		g_msg_loop_count = handled;
		on_idle();
		loop_start = CPU::QPC();
		handled = 0;
	}
}

void mt_DiscordThread(void*)
{
	while (true)
	{
		if (!pApp)
		{
			Msg("[Discord] pApp destroyed, killing thread");
			return;
		}

		//Discord
		if (use_discord && psDeviceFlags2.test(rsDiscord))
		{
			START_PROFILE("Discord");
			discord_core->RunCallbacks();
			updateDiscordPresence();
			STOP_PROFILE;
			Sleep(int(discord_update_rate * 1000));
		}
		else
		{
			Sleep(1000); // Sleep for 1 second if Discord is not used or disabled
		}
	}
}

void CRenderDevice::Run()
{
	// DUMP_PHASE;
	g_bLoaded = FALSE;
	Log("Starting engine...");
	thread_name("X-RAY Primary thread");
	// Startup timers and calculate timer delta
	dwTimeGlobal = 0;
	Timer_MM_Delta = 0;
	{
		u32 time_mm = timeGetTime();
		while (timeGetTime() == time_mm); // wait for next tick
		u32 time_system = timeGetTime();
		u32 time_local = TimerAsync();
		Timer_MM_Delta = time_system - time_local;
	}

	// Start extra threads
	thread_spawn(mt_FreezeThread, "Freeze detecting thread", 0, 0);
	thread_spawn(mt_DiscordThread, "X-RAY Discord thread", 0, 0);

	// Message cycle
	seqAppStart.Process(rp_AppStart);

	//m_pRender->ClearTarget();
	if (g_dedicated_server)
		b_is_Active = TRUE; // Anomaly Coop: the hidden window is never activated, and the clocks of an inactive game stand still
	else
		SetForegroundWindow(m_hWnd);
	message_loop();

	seqAppEnd.Process(rp_AppEnd);

	secondary_tasks.wait();
	script_sound_deferred::drain(); // coop: release remaining sounds before the sound core shuts down
	ParticleWorkerCallback.clear();
}

u32 app_inactive_time = 0;
u32 app_inactive_time_start = 0;

// A long one to the log (stat_frame_pacing): whose OnFrame
static void __fastcall rp_Frame_timed(void* p)
{
	const u64 t0 = CPU::QPC();
	static_cast<pureFrame*>(p)->OnFrame();
	const double ms = double(CPU::QPC() - t0) * 1000.0 / double(CPU::qpc_freq);
	if (ms > 20.0)
		Msg("* [Frame] %.1f ms: %s's OnFrame", ms, typeid(*static_cast<pureFrame*>(p)).name());
}

void CRenderDevice::FrameMove()
{
	PROF_EVENT("Render: Frame Move");

	if (InterlockedExchange(&g_monitor_list_dirty, 0))
		refresh_vid_monitor_list();

	dwFrame++;
	Core.dwFrame = dwFrame;
	renderdoc_poll_captures();
	dwTimeContinual = coop::continual_ms(TimerMM.GetElapsed_ms(), app_inactive_time, app_inactive_time_start, !!b_is_Active); // Anomaly Coop: it never goes back
	if (psDeviceFlags.test(rsConstantFPS))
	{
		PROF_EVENT("Constant FPS");

		// 20ms = 50fps
		//fTimeDelta = 0.020f;
		//fTimeGlobal += 0.020f;
		//dwTimeDelta = 20;
		//dwTimeGlobal += 20;
		// 33ms = 30fps
		fTimeDelta = 0.033f;
		fTimeGlobal += 0.033f;
		dwTimeDelta = 33;
		dwTimeGlobal += 33;
	}
	else if (g_dbg_freeze)
	{
		// dbg_freeze: time stands still (game logic, wind, particles, shader timers, the upscaler's jitter), frames
		// keep rendering: the same view renders the same image, for comparing render changes by screenshots
		fTimeDelta = 0.f;
		dwTimeDelta = 0;
		Timer.Start();
	}
	else
	{
		PROF_EVENT("Timer FPS");

		// Timer
		float fPreviousFrameTime = Timer.GetElapsed_sec();
		Timer.Start(); // previous frame
		// r__frame_time_smoothing: the step is the mean of the last two frame intervals. The DX12 exe's frame starts can
		// come in pairs (12 and 21 ms with the recording worker while the GPU shows a frame every 16.4 ms): motion
		// stepped by them judders on an evenly paced screen. The mean follows the screen; the game's time falls behind
		// the clock by half a frame at most
		static float s_prev_frame_time = 0.f;
		const float step = ps_frame_time_smoothing && s_prev_frame_time > 0.f ? 0.5f * (fPreviousFrameTime + s_prev_frame_time)
		                                                                        : fPreviousFrameTime;
		s_prev_frame_time = fPreviousFrameTime;
		fTimeDelta = 0.1f * fTimeDelta + 0.9f * step;
		// smooth random system activity - worst case ~7% error
		//fTimeDelta = 0.7f * fTimeDelta + 0.3f*fPreviousFrameTime; // smooth random system activity
		if (fTimeDelta > .1f)
			fTimeDelta = .1f; // limit to 15fps minimum
		if (fTimeDelta <= 0.f)
			fTimeDelta = EPS_S + EPS_S; // limit to 15fps minimum
		if (Paused())
			fTimeDelta = 0.0f;
		// u64 qTime = TimerGlobal.GetElapsed_clk();
		fTimeGlobal = TimerGlobal.GetElapsed_sec(); //float(qTime)*CPU::cycles2seconds;
		u32 _old_global = dwTimeGlobal;
		dwTimeGlobal = TimerGlobal.GetElapsed_ms();
		dwTimeDelta = dwTimeGlobal - _old_global;
	}

	// Frame move
	Statistic->EngineTOTAL.Begin();

	ShaderBus::frame_latch();
	
	START_PROFILE("Process seqFrame");
	Device.seqFrame.Process(g_bEnableStatGather ? rp_Frame_timed : rp_Frame);
	STOP_PROFILE;

	// Anomaly Coop: free cursor in windowed menus: a menu may have opened or closed this frame
	UpdateCursorClip();
	
	g_bLoaded = TRUE;
	
	Statistic->EngineTOTAL.End();
}

ENGINE_API BOOL bShowPauseString = TRUE;

void CRenderDevice::Pause(BOOL bOn, BOOL bTimer, BOOL bSound, LPCSTR reason)
{
	PROF_EVENT();

	static int snd_emitters_ = -1;

	if (g_bBenchmark || g_dedicated_server) // Anomaly Coop: a map server serves players, it never stops the clock
		return;
#ifndef DEDICATED_SERVER
	if (bOn)
	{
		if (!Paused())
			bShowPauseString =
#ifdef INGAME_EDITOR
                editor() ? FALSE :
#endif // #ifdef INGAME_EDITOR
#ifdef DEBUG
                !xr_strcmp(reason, "li_pause_key_no_clip") ? FALSE :
#endif // DEBUG
				TRUE;

		if (bTimer && (!g_pGamePersistent || g_pGamePersistent->CanBePaused()))
		{
			g_pauseMngr().Pause(true);
#ifdef DEBUG
            if (!xr_strcmp(reason, "li_pause_key_no_clip"))
                TimerGlobal.Pause(FALSE);
#endif // DEBUG
		}

		if (bSound && ::Sound)
		{
			snd_emitters_ = ::Sound->pause_emitters(true);
#ifdef DEBUG
			// Log("snd_emitters_[true]",snd_emitters_);
#endif // DEBUG
		}
	}
	else
	{
		if (bTimer && g_pauseMngr().Paused())
		{
			fTimeDelta = EPS_S + EPS_S;
			g_pauseMngr().Pause(false);
		}

		if (bSound)
		{
			if (snd_emitters_ > 0) //avoid crash
			{
				snd_emitters_ = ::Sound->pause_emitters(false);
#ifdef DEBUG
				// Log("snd_emitters_[false]",snd_emitters_);
#endif
			}
			else
			{
#ifdef DEBUG
                Log("Sound->pause_emitters underflow");
#endif
			}
		}
	}

#endif
}

bool CRenderDevice::Paused()
{
	return g_pauseMngr().Paused();
}

// Anomaly Coop: free cursor in windowed menus
// The one place that calls ClipCursor while the game runs: the render layers, the screenmode console command, device
// create / reset and the main menu all come here. cursor_should_clip() decides; ClipCursor runs only when the answer
// or the client rectangle changes. `force` re-applies it regardless (after a reset, a resize or an activation the
// rectangle may have moved). Main thread only. ShowCursor is not touched here.
void CRenderDevice::UpdateCursorClip(bool force)
{
	if (!m_hWnd || g_dedicated_server) // Anomaly Coop: ClipCursor is the desktop's, it would catch the player's cursor
		return;

	const bool want_clip = cursor_should_clip(m_window_focused, g_screenmode, m_ui_cursor_visible.load(),
		static_cast<u32>(g_free_cursor));

	RECT rect = {};
	if (want_clip)
	{
		GetClientRect(m_hWnd, &rect);
		MapWindowPoints(m_hWnd, nullptr, reinterpret_cast<LPPOINT>(&rect), 2);
	}

	if (!force && want_clip == m_cursor_clipped && (!want_clip || EqualRect(&rect, &m_cursor_clip_rect)))
		return;

	if (!ClipCursor(want_clip ? &rect : nullptr))
		return; // refused (another desktop is active, say): keep the cache as it was, the next call tries again

	m_cursor_clipped = want_clip;
	m_cursor_clip_rect = rect;
}

// coop: a window switch blocks the main thread inside its window message: in exclusive fullscreen the render's handler
// (CHW::OnAppActivate / OnAppDeactivate, maybe the first of its sequence) makes the swap chain leave or take the display, for
// many seconds on some systems. The game layer holds its session link from before the sequence on
// (IGame_Persistent::OnWindowSwitchBegin), and its next frame decides again, as after a device reset. A switch of
// coop::device::kLongMs or more gets a line on the steady clock.
static u64 coop_window_switch_begins()
{
	if (g_pGamePersistent)
		g_pGamePersistent->OnWindowSwitchBegin();
	return coop::device::steady_ms();
}

static void coop_window_switch_ended(LPCSTR head, u64 from_ms)
{
	coop_tell(coop::device::took(head, from_ms, coop::device::steady_ms()));
}

void CRenderDevice::OnWM_Activate(WPARAM wParam, LPARAM lParam)
{
	if (g_dedicated_server)
		return; // Anomaly Coop: active from Run() on, whatever the desktop does

	u16 fActive = LOWORD(wParam);
	BOOL fMinimized = (BOOL)HIWORD(wParam);
	BOOL bActive = ((fActive != WA_INACTIVE) && (!fMinimized)) ? TRUE : FALSE;

	m_window_focused = (bActive != FALSE); // Anomaly Coop: free cursor in windowed menus

	if (psDeviceFlags2.test(rsAlwaysActive) && g_screenmode != 2)
	{
		Device.b_is_Active = TRUE;

		if (Device.b_hide_cursor != bActive)
		{
			Device.b_hide_cursor = bActive;

			if (Device.b_hide_cursor)
			{
				ShowCursor(FALSE);
				UpdateCursorClip(true); // Anomaly Coop: free cursor in windowed menus
				pInput->OnAppActivate();
			}
			else
			{
				ShowCursor(TRUE);
				UpdateCursorClip(true); // Anomaly Coop: free cursor in windowed menus
				pInput->OnAppDeactivate();
			}
		}

		return;
	}

	if (bActive != Device.b_is_Active)
	{
		Device.b_is_Active = bActive;

		if (Device.b_is_Active)
		{
			const u64 coop_switch_from = coop_window_switch_begins(); // coop: the session link is held through the switch
			Device.seqAppActivate.Process(rp_AppActivate);
			coop_window_switch_ended("* device: activating the window took", coop_switch_from); // coop: a long switch gets a line
			app_inactive_time += TimerMM.GetElapsed_ms() - app_inactive_time_start;

#ifndef DEDICATED_SERVER
# ifdef INGAME_EDITOR
            if (!editor())
# endif // #ifdef INGAME_EDITOR
			ShowCursor(FALSE);
			UpdateCursorClip(true); // Anomaly Coop: free cursor in windowed menus
#endif // #ifndef DEDICATED_SERVER
		}
		else
		{
			app_inactive_time_start = TimerMM.GetElapsed_ms();
			const u64 coop_switch_from = coop_window_switch_begins(); // coop: the session link is held through the switch
			Device.seqAppDeactivate.Process(rp_AppDeactivate);
			coop_window_switch_ended("* device: deactivating the window took", coop_switch_from); // coop: a long switch gets a line
			ShowCursor(TRUE);
			UpdateCursorClip(true); // Anomaly Coop: free cursor in windowed menus
		}
	}
}

void CRenderDevice::AddSeqFrame(pureFrame* f, bool mt)
{
	PROF_EVENT();

	if (mt)
		seqFrameMT.Add(f, REG_PRIORITY_HIGH);
	else
		seqFrame.Add(f, REG_PRIORITY_LOW);
}

void CRenderDevice::RemoveSeqFrame(pureFrame* f)
{
	PROF_EVENT();

	seqFrameMT.Remove(f);
	seqFrame.Remove(f);
}

CLoadScreenRenderer::CLoadScreenRenderer()
	: b_registered(false)
{
}

void CLoadScreenRenderer::start(bool b_user_input)
{
	PROF_EVENT();

	Device.seqRender.Add(this, 0);
	b_registered = true;
	b_need_user_input = b_user_input;
}

void CLoadScreenRenderer::stop()
{
	PROF_EVENT();

	if (!b_registered)
		return;
	Device.seqRender.Remove(this);
	pApp->destroy_loading_shaders();
	b_registered = false;
	b_need_user_input = false;
}

void CLoadScreenRenderer::OnRender()
{
	PROF_EVENT();

	pApp->load_draw_internal();
}

void CSecondVPParams::SetSVPActive(bool bState) //--#SM+#-- +SecondVP+
{
	const bool was_active = isActive.load(std::memory_order_acquire);
	if (scope_svp_enabled < 2)
	{
		if (bState != was_active)
		{
			if (!bState)
				isActive.store(false, std::memory_order_release);
			m_svp_session.fetch_add(1, std::memory_order_acq_rel);
			InvalidateOpticConfig();
			if (bState)
			{
				ClearWeaponPose();
				ClearSight();
				dlss_reset_next = true;
				isActive.store(true, std::memory_order_release);
			}
		}
		if (!bState)
		{
			ClearWeaponPose();
			ClearSight();
		}
		if (g_pGamePersistent != NULL)
			g_pGamePersistent->m_pGShaderConstants->m_blender_mode.z = bState ? 1.0f : 0.0f;
		return;
	}
	if (bState != was_active)
	{
		if (!bState)
		{
			isActive.store(false, std::memory_order_release);
			m_svp_session.fetch_add(1, std::memory_order_acq_rel);
			InvalidateOpticConfig();
		}
		if (bState)
		{
			xrCriticalSectionGuard guard(m_snapshot_lock);
			m_weapon_pose = WeaponPoseSnapshot{};
			dlss_reset_next = true;
			isActive.store(true, std::memory_order_release);
		}
	}
	if (!bState)
	{
		xrCriticalSectionGuard guard(m_snapshot_lock);
		m_weapon_pose = WeaponPoseSnapshot{};
		m_sight = SightSnapshot{};
	}
	if (g_pGamePersistent != NULL)
		g_pGamePersistent->m_pGShaderConstants->m_blender_mode.z = bState ? 1.0f : 0.0f;
}

bool CSecondVPParams::IsSVPFrame() //--#SM+#-- +SecondVP+
{
	if (Device.true_pip_on)
		return m_render_pass_is_svp;
	return IsSVPActive() && Device.dwFrame % frameDelay == 0;
}

void CRenderDevice::prepare_matrices()
{
	auto svp = m_SecondViewport.IsSVPFrame();
	// per-viewport previous matrices (0 = main, 1 = SVP) for motion vectors
	mView_prev = Device.matrices_previous[svp].mView;
	mProject_prev = Device.matrices_previous[svp].mProject;
	m_pRender->SetCacheXform_prev(mView_prev, mProject_prev);
	// grass + wind prev stay once-per-frame in the device frame fn, not here, because
	// prepare_matrices runs per SetActive and wind prev=saved/saved=cur is not idempotent
}
