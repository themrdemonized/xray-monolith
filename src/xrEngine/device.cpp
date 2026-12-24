#include "stdafx.h"
#include "../xrCDB/frustum.h"
#include "xr_ioconsole.h"
#include "xr_input.h"
#include "../xrCore/profiler.h"

#pragma warning(disable : 4995)
// mmsystem.h
#define MMNOSOUND
#define MMNOMIDI
#define MMNOAUX
#define MMNOMIXER
#define MMNOJOY
#include <mmsystem.h>
// d3dx9.h
#include <d3dx9.h>
#pragma warning(default : 4995)

#include "x_ray.h"
#include "discord\discord.h"
#include "render.h"
#include "renderdoc_integration.h"
#include <chrono>

// must be defined before include of FS_impl.h
#define INCLUDE_FROM_ENGINE
#include "../xrCore/FS_impl.h"

#ifdef INGAME_EDITOR
#include "../include/editor/ide.hpp"
#include "engine_impl.hpp"
#endif // #ifdef INGAME_EDITOR

#include "xrSash.h"
#include "igame_persistent.h"
#include "shader_bus.h"

#include "CustomHUD.h"
#include "EngineThreading.h"
#include "IGame_Level.h"

#include "Rain.h"

#pragma comment(lib, "d3dx9.lib")

ENGINE_API CRenderDevice Device;
ENGINE_API CLoadScreenRenderer load_screen_renderer;
ENGINE_API CRenderDevice* DevicePtr = nullptr;

ENGINE_API xr_atomic_bool g_bRendering = false;
#if XRCORE_PROFILER == PROFILER_OPTICK
// Frames left in a profiler capture started by prof_capture
ENGINE_API int g_prof_capture_frames = 0;
#endif
extern ENGINE_API float psHUD_FOV;
extern float psCAM_ATTACHED_FOV;
extern ENGINE_API float psCamAttachedFOV;

BOOL g_bLoaded = FALSE;
ref_light precache_light = 0;

BOOL mt_calc_bones = TRUE;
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
    PROF_EVENT("Render: Begin", PROF_CAT(Rendering));

#ifndef DEDICATED_SERVER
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

void CRenderDevice::End(void)
{
    PROF_EVENT("Render: End", PROF_CAT(Rendering));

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

            if (precache_light)
            {
                precache_light->set_active(false);
                precache_light.destroy();
            }
            ::Sound->set_master_volume(1.f);

            m_pRender->ResourcesDestroyNecessaryTextures();

            Msg("* [x-ray]: Handled Necessary Textures Destruction");
            Memory.mem_compact();
            //Msg("* MEMORY USAGE: %lld K", Memory.mem_usage() / 1024);
            //Msg("* End of synchronization A[%d] R[%d]", b_is_Active, b_is_Ready);

#ifdef FIND_CHUNK_BENCHMARK_ENABLE
            g_find_chunk_counter.flush();
#endif // FIND_CHUNK_BENCHMARK_ENABLE
        }
    }

    g_bRendering = false;
    // end scene
    // Present goes here, so call OA Frame end.
    if (g_SASH.IsBenchmarkRunning())
        g_SASH.DisplayFrame(Device.fTimeGlobal);
    m_pRender->End();

#ifdef INGAME_EDITOR
    if (load_finished && m_editor)
        m_editor->on_load_finished();
#endif // #ifdef INGAME_EDITOR
#endif
}

void CRenderDevice::PreCache(u32 amount, bool b_draw_loadscreen, bool b_wait_user_input)
{
#ifdef DEDICATED_SERVER
    amount = 0;
#else
    if (m_pRender->GetForceGPU_REF())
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

    POINT cursorPos;
    GetCursorPos(&cursorPos);
    g_StartupMonitor = MonitorFromPoint(cursorPos, MONITOR_DEFAULTTOPRIMARY);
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
extern u32 g_screenmode;

CTimer FreezeTimer;
void mt_FreezeThread(void* ptr)
{
    float freezetime = 0.f;
    float repeatcheck = 500.f;

    while (true)
    {
        PROF_EVENT(PROF_CAT(Debug));

        if (g_loading_events.size())
            freezetime = 25000.0f;
        else
            freezetime = 5000.0f;

        repeatcheck = 500.f;

        START_PROFILE("Check timer", PROF_CAT(Debug));
        if (FreezeTimer.GetElapsed_sec() * 1000.f > freezetime)
        {
            xrLogger::FlushLog();
            repeatcheck = 5000.f;
        }
        STOP_PROFILE;

        Sleep(repeatcheck);
    }
}

void CRenderDevice::SetStreamlineMarker(sl::PCLMarker marker)
{
#if defined(STATIC_RENDERER_R4)
    if (PCL_currentFrame)
        slPCLSetMarker(marker, *PCL_currentFrame);
#else
    (void)marker;
#endif
}

void CRenderDevice::on_idle()
{
#if defined(STATIC_RENDERER_R4)
    if (slGetNewFrameToken(PCL_currentFrame) != sl::Result::eOk)
        PCL_currentFrame = nullptr;

    if (Device.slDoPCL)
    {
        SetStreamlineMarker(sl::PCLMarker::ePCLatencyPing);
        Device.slDoPCL = false;
    }
#endif

    FreezeTimer.Start();

    if (!b_is_Ready)
    {
        Sleep(100);
        return;
    }

    PROF_FRAME("Main Thread");

#if XRCORE_PROFILER == PROFILER_OPTICK
    if (g_prof_capture_frames > 0 && --g_prof_capture_frames == 0)
    {
        PROF_STOP_CAPTURE();
        string_path fn;
        FS.update_path(fn, "$logs$", "optick.opt");
        FILETIME before;
        GetSystemTimeAsFileTime(&before);
        PROF_SAVE_CAPTURE(fn);
        // Optick reports success even when it cannot open the file, so the file itself is checked
        WIN32_FILE_ATTRIBUTE_DATA fa;
        if (GetFileAttributesExA(fn, GetFileExInfoStandard, &fa) && CompareFileTime(&fa.ftLastWriteTime, &before) >= 0 && (fa.nFileSizeLow || fa.nFileSizeHigh))
            Msg("~ profiler capture saved to %s", fn);
        else
            Msg("! profiler capture could not be saved to %s", fn);
    }
#endif

#ifdef DEDICATED_SERVER
    u32 FrameStartTime = TimerGlobal.GetElapsed_ms();
#endif

    START_PROFILE("Set stat gathering", PROF_CAT(Debug));
    if (psDeviceFlags.test(rsStatistic))
        g_bEnableStatGather = TRUE;
    else
        g_bEnableStatGather = FALSE;
    STOP_PROFILE;

    if (g_loading_events.size())
    {
        // Loads lower the perf hub's gate, so the hub skips the frames they span
        frame_record_on = false;
        {
            PROF_EVENT("Loading...", PROF_CAT(UI));
            if (g_loading_events.front()())
                g_loading_events.pop_front();
        }
        PROF_EVENT("LoadDraw", PROF_CAT(UI));
        pApp->LoadDraw();
        return;
    }

    if (!Device.dwPrecacheFrame && !g_SASH.IsBenchmarkRunning() && g_bLoaded)
    {
        PROF_EVENT("Start xrSASH Benchmark", PROF_CAT(Debug));
        g_SASH.StartBenchmark();
    }

    if (Device.ModelDefferClear)
    {
        Device.ModelDefferClear();
    }

    {
        PROF_EVENT("seqParallelBeforRender", PROF_CAT(GameLogic));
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

    // The perf hub raises the gate in seqFrame, so it holds from FrameMove to the next
    if (frame_record_on)
        frame_record.start = CPU::QPC();
    FrameMove();
    const bool record = frame_record_on;

    if (g_pGamePersistent != nullptr)
    {
        PROF_EVENT("Update Particles", PROF_CAT(VFX));
        g_pGamePersistent->UpdateParticles();
    }
    secondary_tasks.run(&XRay::Engine::PreRenderThread);

    // Precache
    if (dwPrecacheFrame)
    {
        // Precache frames are part of the load for the perf hub too
        frame_record_on = false;
        PROF_EVENT("Precache frame", PROF_CAT(Rendering));
        float factor = float(dwPrecacheFrame) / float(dwPrecacheTotal);
        float angle = PI_MUL_2 * factor;
        vCameraDirection.set(_sin(angle), 0, _cos(angle));
        vCameraDirection.normalize();
        vCameraTop.set(0, 1, 0);
        vCameraRight.crossproduct(vCameraTop, vCameraDirection);

        mView.build_camera_dir(vCameraPosition, vCameraDirection, vCameraTop);
    }

    START_PROFILE("Matrices", PROF_CAT(Camera));
    mFullTransform3DIcons.mul(mProject3DIcons, mView);
    mViewHud_prev = mViewHud;
    mProjectHud_prev = mProjectHud;
    mFullTransformHud_prev.mul(mProjectHud, mView);
    mViewCam_prev = mViewCam;
    mProjectCam_prev = mProjectCam;
    mFullTransformCam_prev.mul(mProjectCam, mView);

    mProjectHud.build_projection(deg2rad(psHUD_FOV * 83.f), fASPECT, R_VIEWPORT_NEAR, g_pGamePersistent->Environment().CurrentEnv->far_plane);
    mProjectCam.build_projection(deg2rad(psCamAttachedFOV * psCAM_ATTACHED_FOV), fASPECT, R_VIEWPORT_NEAR, g_pGamePersistent->Environment().CurrentEnv->far_plane);
    mProjectCamAttached = mProjectCam;

    mViewHud.set(mView);
    mViewCam.set(mView);
    mFullTransformHud.mul(mProjectHud, mViewHud);
    mFullTransformCam.mul(mProjectCam, mViewCam);
    mFullTransformCamAttached = mFullTransformCam;

    // Save previous frame grass benders data
    IGame_Persistent::grass_data& GData = g_pGamePersistent->grass_shader_data;

    GData.prev_pos[0].set(Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z, -1);
    GData.prev_dir[0].set(0.0f, -99.0f, 0.0f, 1.0f);

    for (int pBend = 1; pBend < _min(16, ps_ssfx_grass_interactive.y + 1); pBend++)
    {
        GData.prev_pos[pBend].set(GData.pos[pBend].x, GData.pos[pBend].y, GData.pos[pBend].z, GData.radius_curr[pBend]);
        GData.prev_dir[pBend].set(GData.dir[pBend].x, GData.dir[pBend].y, GData.dir[pBend].z, GData.str[pBend]);
    }

#ifndef DEDICATED_SERVER
    // Snapshot both sets of constants before GameThread can move or remove benders.
    if (::Render)
        ::Render->CaptureGrassBenders();
#endif

    // Save wind animation position
    wind_anim_prev = wind_anim_saved;
    wind_anim_saved = g_pGamePersistent->Environment().wind_anim;

    // Only the final view advances world history, including on precache frames.
    CommitCameraFrame();

    STOP_PROFILE;

    // TODO: Try to move this upper
    secondary_tasks.run(&XRay::Engine::PreRenderPostTransformsThread);
    if (mt_calc_bones)
        calculate_bones_tasks.run(&XRay::Engine::CalculateBonesThread);
    else
        XRay::Engine::CalculateBonesThread();

    Device.isRendering.store(true, std::memory_order_relaxed);
    Device.LuaGCFrameStart.store(0, std::memory_order_relaxed);
    Device.LuaGCDone = false;
    Device.LuaGCCount = 0;

#if defined(STATIC_RENDERER_R4)
    if (PCL_currentFrame)
        slReflexSleep(*PCL_currentFrame);
#endif

    secondary_tasks.run(&XRay::Engine::GameThread);

    if (record)
        frame_record.cap[0] = CPU::QPC();
#ifdef ECO_RENDER // ECO_RENDER START
    if (Device.Paused() || IsMainMenuActive() || ps_framelimiter)
    {
        PROF_EVENT("Eco Render", PROF_CAT(Wait));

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
    if (record)
        frame_record.cap[1] = CPU::QPC();

    bool frame_skipped = false;
#ifndef DEDICATED_SERVER
    SetStreamlineMarker(sl::PCLMarker::eRenderSubmitStart);

    Statistic->RenderTOTAL_Real.FrameStart();
    Statistic->RenderTOTAL_Real.Begin();

    if (b_is_Active && Begin())
    {
        START_PROFILE("Process seqRender", PROF_CAT(Rendering));
        seqRender.Process(rp_Render);
        STOP_PROFILE;

        if (psDeviceFlags.test(rsCameraPos) || psDeviceFlags.test(rsStatistic) || Statistic->errors.size())
        {
            PROF_EVENT("Draw statistics", PROF_CAT(Debug));
            RENDER_SCOPE(stats);
            Statistic->Show();
        }

        End();
    }
    else
        frame_skipped = true;
    Statistic->RenderTOTAL_Real.End();
    Statistic->RenderTOTAL_Real.FrameEnd();
    Statistic->RenderTOTAL.accum = Statistic->RenderTOTAL_Real.accum;

    SetStreamlineMarker(sl::PCLMarker::eRenderSubmitEnd);
#endif
    const u64 renderEnd = CPU::QPC();
    const u64 gcFrameStart = Device.LuaGCFrameStart.load(std::memory_order_relaxed);
    if (gcFrameStart && renderEnd > gcFrameStart)
    {
        const u64 renderDuration = renderEnd - gcFrameStart;
        const u64 previousRenderDuration = Device.LuaGCRenderDuration.load(std::memory_order_relaxed);
        const u64 averageRenderDuration = previousRenderDuration
                                              ? (previousRenderDuration * 3 + renderDuration) / 4
                                              : renderDuration;
        Device.LuaGCRenderDuration.store(averageRenderDuration, std::memory_order_relaxed);
    }
    Device.isRendering.store(false, std::memory_order_relaxed);

    calculate_bones_tasks.wait();
    if (record)
        frame_record.join[0] = CPU::QPC();
    {
        PROF_EVENT("secondary_tasks.wait", PROF_CAT(Wait));
        secondary_tasks.wait();
    }
    // The game thread writes text during the frame, so the skipped text is cleared after it ends
    if (frame_skipped)
        g_pGamePersistent->OnFrameSkipped();
#ifndef DEDICATED_SERVER
    // Begin can fail, or the menu can replace the level's render callback.
    if (::Render)
        ::Render->CancelEarlyVisibility();
#endif
    if (record)
    {
        frame_record.join[1] = CPU::QPC();
        frame_record.frame = dwFrame;
    }

    if (psLua_ParallelGC_debug && psLua_ParallelGC && Device.LuaGCDebug)
    {
        Device.LuaGCDebug();
    }

#ifdef DEDICATED_SERVER
    u32 FrameEndTime = TimerGlobal.GetElapsed_ms();
    u32 FrameTime = (FrameEndTime - FrameStartTime);
    u32 DSUpdateDelta = 1000 / g_svDedicateServerUpdateReate;
    if (FrameTime < DSUpdateDelta)
        Sleep(DSUpdateDelta - FrameTime);
#endif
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
    PROF_EVENT(PROF_CAT(IO));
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
    while (msg.message != WM_QUIT)
    {
        if (PeekMessage(&msg, NULL, 0U, 0U, PM_REMOVE))
        {
            TranslateMessage(&msg);

#if defined(STATIC_RENDERER_R4)
            if (Device.PCL_currentFrame)
            {
                sl::ReflexState state{};
                if (SL_SUCCEEDED(res, slReflexGetState(state)))
                {
                    if (state.statsWindowMessage == msg.message)
                        Device.slDoPCL = true;
                }
            }
#endif

            DispatchMessage(&msg);
            continue;
        }
#ifndef DEDICATED_SERVER
        if (xrDebug::unattended())
        {
            update_unattended_focus();
            retry_unattended_fullscreen();
        }
#endif
        on_idle();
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
            START_PROFILE("Discord", PROF_CAT(Network));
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
        while (timeGetTime() == time_mm)
            ; // wait for next tick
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
    if (!unattended_background())
        SetForegroundWindow(m_hWnd);
    message_loop();

    seqAppEnd.Process(rp_AppEnd);

    calculate_bones_tasks.wait();
    secondary_tasks.wait();
    ParticleWorkerCallback.clear();

    // the precache light must go before the spatial light database is deleted
    if (precache_light)
    {
        precache_light->set_active(false);
        precache_light._set(NULL);
    }
}

u32 app_inactive_time = 0;
u32 app_inactive_time_start = 0;

void CRenderDevice::CaptureCameraFrame(CameraFrame& camera) const
{
    camera.frame = dwFrame;
    camera.width = Real_Width;
    camera.height = Real_Height;
    camera.fov = fFOV;
    camera.aspect = fASPECT;
    camera.viewport_near = ViewportNear;
    camera.far_plane = g_pGamePersistent->Environment().CurrentEnv->far_plane;
    camera.eye = vCameraPosition;
    camera.direction = vCameraDirection;
    camera.top = vCameraTop;
    camera.right = vCameraRight;
    camera.view = mView;
    camera.project = mProject;
    camera.inv_view = mInvView;
    camera.transform.mul(camera.project, camera.view);
    if (!D3DXMatrixInverse((D3DXMATRIX*)&camera.inv_transform, nullptr, (const D3DXMATRIX*)&camera.transform))
        camera.inv_transform = mInvFullTransform;
    camera.prev_view = mView_saved;
    camera.prev_project = mProject_saved;
    camera.prev_transform = mFullTransform_saved;
}

bool CRenderDevice::CameraInputsMatch(const CameraFrame& camera) const
{
    return camera.frame == dwFrame && camera.width == Real_Width && camera.height == Real_Height &&
           camera.fov == fFOV && camera.aspect == fASPECT && camera.viewport_near == ViewportNear &&
           camera.far_plane == g_pGamePersistent->Environment().CurrentEnv->far_plane &&
           !memcmp(&camera.eye, &vCameraPosition, sizeof(Fvector)) &&
           !memcmp(&camera.direction, &vCameraDirection, sizeof(Fvector)) &&
           !memcmp(&camera.top, &vCameraTop, sizeof(Fvector)) &&
           !memcmp(&camera.right, &vCameraRight, sizeof(Fvector)) &&
           !memcmp(&camera.view, &mView, sizeof(Fmatrix)) &&
           !memcmp(&camera.project, &mProject, sizeof(Fmatrix)) &&
           !memcmp(&camera.inv_view, &mInvView, sizeof(Fmatrix));
}

const CRenderDevice::CameraFrame& CRenderDevice::StageCameraFrame()
{
    PROF_EVENT("Camera: stage frame", PROF_CAT(Camera));
    if (!cameraStaged)
    {
        // CurrentCameraFrame must still describe the last committed view until
        // the end of the update, even on consecutive staged frames.
        if (reuseStagedCamera)
        {
            lateCamera = stagedCamera;
            reuseStagedCamera = false;
        }
        CaptureCameraFrame(stagedCamera);
        cameraStaged = true;
    }
    return stagedCamera;
}

bool CRenderDevice::IsCameraFrameCurrent(const CameraFrame& camera) const
{
    // A callback can still change the view between publication and Calculate.
    return &camera == &CurrentCameraFrame() && CameraInputsMatch(camera) &&
           !memcmp(&camera.transform, &mFullTransform, sizeof(Fmatrix)) &&
           !memcmp(&camera.prev_view, &mView_prev, sizeof(Fmatrix)) &&
           !memcmp(&camera.prev_project, &mProject_prev, sizeof(Fmatrix));
}

void CRenderDevice::CommitCameraFrame()
{
    PROF_EVENT("Camera: commit frame", PROF_CAT(Camera));
    reuseStagedCamera = cameraStaged && CameraInputsMatch(stagedCamera);
    PROF_TAG("Camera staged", u32(cameraStaged));
    PROF_TAG("Camera reused", u32(reuseStagedCamera));
    if (!reuseStagedCamera)
        CaptureCameraFrame(lateCamera);
    const auto& camera = CurrentCameraFrame();

    mFullTransform = camera.transform;
    mInvFullTransform = camera.inv_transform;
    mView_prev = camera.prev_view;
    mProject_prev = camera.prev_project;
    mFullTransform_prev = camera.prev_transform;
    m_pRender->SetCacheXform(mView, mProject);
    m_pRender->SetCacheXform_prev(mView_prev, mProject_prev);

    vCameraPosition_saved = camera.eye;
    mFullTransform_saved = camera.transform;
    mView_saved = camera.view;
    mProject_saved = camera.project;
}

void CRenderDevice::FrameMove()
{
    PROF_EVENT("Render: Frame Move", PROF_CAT(Rendering));

    if (InterlockedExchange(&g_monitor_list_dirty, 0))
        refresh_vid_monitor_list();

    cameraStaged = false;
    dwFrame++;
    Core.dwFrame = dwFrame;
    renderdoc_poll_captures();
    dwTimeContinual = TimerMM.GetElapsed_ms() - app_inactive_time;
    if (psDeviceFlags.test(rsConstantFPS))
    {
        PROF_EVENT("Constant FPS", PROF_CAT(Debug));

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
    else
    {
        PROF_EVENT("Timer FPS", PROF_CAT(Debug));

        // Timer
        float fPreviousFrameTime = Timer.GetElapsed_sec();
        Timer.Start(); // previous frame
        fTimeDelta = 0.1f * fTimeDelta + 0.9f * fPreviousFrameTime;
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

    START_PROFILE("Process seqFrame", PROF_CAT(GameLogic));
    Device.seqFrame.Process(rp_Frame);
    ShaderBus::frame_latch_late();
    STOP_PROFILE;

    g_bLoaded = TRUE;

    Statistic->EngineTOTAL.End();
}

ENGINE_API BOOL bShowPauseString = TRUE;

void CRenderDevice::Pause(BOOL bOn, BOOL bTimer, BOOL bSound, LPCSTR reason)
{
    PROF_EVENT(PROF_CAT(GameLogic));

    static int snd_emitters_ = -1;

    if (g_bBenchmark)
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
                !xr_strcmp(reason, "li_pause_key_no_clip") ? FALSE
                                                           :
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

bool CRenderDevice::unattended_background() const
{
    return xrDebug::unattended() && g_screenmode != 2 && GetForegroundWindow() != m_hWnd;
}

bool CRenderDevice::cursor_is_ours() const
{
    return !xrDebug::unattended() || (GetForegroundWindow() == m_hWnd && !IsIconic(m_hWnd));
}

void CRenderDevice::take_cursor_and_input(BOOL take)
{
    if (b_hide_cursor == take)
        return;

    b_hide_cursor = take;
    if (take)
    {
        ShowCursor(FALSE);
        if (m_hWnd)
        {
            RECT winRect;
            GetClientRect(m_hWnd, &winRect);
            MapWindowPoints(m_hWnd, nullptr, reinterpret_cast<LPPOINT>(&winRect), 2);
            ClipCursor(&winRect);
        }
        if (pInput)
            pInput->OnAppActivate();
    }
    else
    {
        ShowCursor(TRUE);
        ClipCursor(NULL);
        if (pInput)
            pInput->OnAppDeactivate();
    }
}

void CRenderDevice::update_unattended_focus()
{
    if (g_screenmode != 2 && b_app_deactivated)
    {
        // left exclusive fullscreen after having alt-tabbed out of it: go on in the background
        b_app_deactivated = false;
        b_is_Active = TRUE;
        app_inactive_time += TimerMM.GetElapsed_ms() - app_inactive_time_start;
        seqAppActivate.Process(rp_AppActivate);
    }
    take_cursor_and_input(cursor_is_ours());
}

void CRenderDevice::retry_unattended_fullscreen()
{
    static bool checked = false;
    if (g_screenmode != 2 || !cursor_is_ours())
    {
        checked = false;
        return;
    }
    // not while a level loads: its tasks use what a reset destroys
    if (checked || !b_is_Ready || !b_is_Active || !g_loading_events.empty() || dwPrecacheFrame)
        return;

    checked = true;
    if (!m_pRender->IsFullscreen())
        Reset(g_pGameLevel != nullptr); // precaching before the first load would hold up the events that end it
}

void CRenderDevice::OnWM_Activate(WPARAM wParam, LPARAM lParam)
{
    u16 fActive = LOWORD(wParam);
    BOOL fMinimized = (BOOL)HIWORD(wParam);
    BOOL bActive = ((fActive != WA_INACTIVE) && (!fMinimized)) ? TRUE : FALSE;

    // an -unattended run goes on without the focus, whatever g_always_active is
    if ((psDeviceFlags2.test(rsAlwaysActive) || xrDebug::unattended()) && g_screenmode != 2)
    {
        Device.b_is_Active = TRUE;

        take_cursor_and_input(bActive && cursor_is_ours());
        return;
    }

    if (bActive != Device.b_is_Active)
    {
        Device.b_is_Active = bActive;
        b_app_deactivated = !bActive; // before the receivers, which can cause another WM_ACTIVATE

        if (Device.b_is_Active)
        {
            Device.seqAppActivate.Process(rp_AppActivate);
            app_inactive_time += TimerMM.GetElapsed_ms() - app_inactive_time_start;

            if (xrDebug::unattended())
            {
                take_cursor_and_input(cursor_is_ours());
                return;
            }

#ifndef DEDICATED_SERVER
#ifdef INGAME_EDITOR
            if (!editor())
#endif // #ifdef INGAME_EDITOR
                ShowCursor(FALSE);
            if (m_hWnd)
            {
                RECT winRect;
                GetClientRect(m_hWnd, &winRect);
                MapWindowPoints(m_hWnd, nullptr, reinterpret_cast<LPPOINT>(&winRect), 2);
                ClipCursor(&winRect);
            }
#endif // #ifndef DEDICATED_SERVER
        }
        else
        {
            app_inactive_time_start = TimerMM.GetElapsed_ms();
            Device.seqAppDeactivate.Process(rp_AppDeactivate);

            if (xrDebug::unattended())
            {
                if (g_screenmode != 2)
                {
                    // a receiver has left exclusive fullscreen, and the later ones have stopped the game again
                    b_app_deactivated = true;
                    app_inactive_time_start = TimerMM.GetElapsed_ms();
                }
                take_cursor_and_input(FALSE);
                return;
            }

            ShowCursor(TRUE);
            ClipCursor(NULL);
        }
    }
}

void CRenderDevice::AddSeqFrame(pureFrame* f, bool mt)
{
    PROF_EVENT(PROF_CAT(GameLogic));

    if (mt)
        seqFrameMT.Add(f, REG_PRIORITY_HIGH);
    else
        seqFrame.Add(f, REG_PRIORITY_LOW);
}

void CRenderDevice::RemoveSeqFrame(pureFrame* f)
{
    PROF_EVENT(PROF_CAT(GameLogic));

    seqFrameMT.Remove(f);
    seqFrame.Remove(f);
}

CLoadScreenRenderer::CLoadScreenRenderer()
    : b_registered(false)
{
}

void CLoadScreenRenderer::start(bool b_user_input)
{
    PROF_EVENT(PROF_CAT(UI));

    Device.seqRender.Add(this, 0);
    b_registered = true;
    b_need_user_input = b_user_input;
}

void CLoadScreenRenderer::stop()
{
    PROF_EVENT(PROF_CAT(UI));

    if (!b_registered)
        return;
    Device.seqRender.Remove(this);
    pApp->destroy_loading_shaders();
    b_registered = false;
    b_need_user_input = false;
}

void CLoadScreenRenderer::OnRender()
{
    PROF_EVENT(PROF_CAT(UI));
    RENDER_SCOPE(load_screen);

    pApp->load_draw_internal();
}

void CRenderDevice::CSecondVPParams::SetSVPActive(bool bState) //--#SM+#-- +SecondVP+
{
    isActive = bState;
    if (g_pGamePersistent != NULL)
        g_pGamePersistent->m_pGShaderConstants->m_blender_mode.z = (isActive ? 1.0f : 0.0f);
}

bool CRenderDevice::CSecondVPParams::IsSVPFrame() //--#SM+#-- +SecondVP+
{
    return IsSVPActive() && Device.dwFrame % frameDelay == 0;
}
