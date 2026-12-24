#pragma once

// Note:
// ZNear - always 0.0f
// ZFar - always 1.0f

//class ENGINE_API CResourceManager;
//class ENGINE_API CGammaControl;

#include "pure.h"
#include "../xrCore/xrSyncronize.h"
//#include "hw.h"
#include "../xrcore/ftimer.h"
#include "stats.h"
//#include "shader.h"
//#include "R_Backend.h"

#include "../3rd party/streamline-sdk-v2.11.1/include/sl_helpers.h"

#include "../build_config_defines.h"

#define VIEWPORT_NEAR Device.ViewportNear //0.2f
#define R_VIEWPORT_NEAR 0.005f

// Shared projection volume for 3D UI icons. X/Y placement and model fitting
// use the same height, so the value defines a coordinate system rather than
// the final on-screen size.
constexpr float UI_3D_ICON_ORTHO_HEIGHT = 2.f;
constexpr float UI_3D_ICON_NEAR_PLANE = 0.01f;
constexpr float UI_3D_ICON_FAR_PLANE = 100.f;
constexpr float UI_3D_ICON_DISTANCE = 10.f;

#define DEVICE_RESET_PRECACHE_FRAME_COUNT 10

// demonized: toggle bone optimization
//#define OPTIMIZE_CALCULATE_BONES

#include "../Include/xrRender/FactoryPtr.h"
#include "../Include/xrRender/RenderDeviceRender.h"
#include "imgui_base.h"

#ifdef INGAME_EDITOR
#include "../Include/editor/interfaces.hpp"
#endif // #ifdef INGAME_EDITOR

class engine_impl;

class IRenderDevice
{
public:
    virtual CStatsPhysics* _BCL StatPhysics() = 0;
    virtual void _BCL AddSeqFrame(pureFrame* f, bool mt) = 0;
    virtual void _BCL RemoveSeqFrame(pureFrame* f) = 0;
};

class ENGINE_API CRenderDeviceData
{
public:
    u32 dwWidth;
    u32 dwHeight;
    u32 clientWidth;
    u32 clientHeight;

    u32 Target_Width;
    u32 Target_Height;
    u32 Real_Width;
    u32 Real_Height;

    float Current_RenderScale = 1.0f;

    typedef enum Upscalers
    {
        NONE = 0,
        FSR = 1,
        DLSS = 2,
    };

    sl::FrameToken* PCL_currentFrame{0};
    bool slDoPCL = false;

    u32 dwPrecacheFrame;
    BOOL b_is_Ready;
    BOOL b_is_Active;
    BOOL b_hide_cursor;
    bool b_app_deactivated; // stopped by seqAppDeactivate, and not resumed by seqAppActivate since
public:
    // Engine flow-control
    u32 dwFrame;

    float fTimeDelta;
    float fTimeGlobal;
    u32 dwTimeDelta;
    u32 dwTimeGlobal;
    u32 dwTimeContinual;

    Fvector2 HaltonJittering[72];

    Fvector vCameraPosition;
    Fvector vCameraDirection;
    Fvector vCameraTop;
    Fvector vCameraRight;

    // demonized: Cam has fixed 83 fov, Hud is psHUD_FOV * 83.f
    Fmatrix mView;
    Fmatrix mViewHud;
    Fmatrix mViewCam;
    Fmatrix mProject;
    Fmatrix mProjectHud;
    Fmatrix mProjectCam;
    Fmatrix mFullTransform;
    Fmatrix mFullTransformHud;
    Fmatrix mFullTransformCam;
    Fmatrix mProjectCamAttached;
    Fmatrix mProject3DIcons;
    Fmatrix mFullTransformCamAttached;
    Fmatrix mFullTransform3DIcons;

    Fmatrix mView_prev;
    Fmatrix mViewHud_prev;
    Fmatrix mViewCam_prev;
    Fmatrix mProject_prev;
    Fmatrix mProjectHud_prev;
    Fmatrix mProjectCam_prev;
    Fmatrix mFullTransform_prev;
    Fmatrix mFullTransformHud_prev;
    Fmatrix mFullTransformCam_prev;

    Fvector4 wind_anim_prev;
    Fvector4 wind_anim_saved;

    // Copies of corresponding members. Used for synchronization.
    Fvector vCameraPosition_saved;

    Fmatrix mView_saved;
    Fmatrix mProject_saved;
    Fmatrix mFullTransform_saved;

    float fFOV;
    float fASPECT;
    float ViewportNear = 0.2f;

protected:
    u32 Timer_MM_Delta;
    CTimer_paused Timer;
    CTimer_paused TimerGlobal;

    //AVO:
    CTimer frame_timer; //TODO: ïðîâåðèòü, íå äóáëèðóåòñÿ-ëè ñõîæèé òàéìåð (alpet)
                        //-AVO

public:
    // Registrators
    CRegistrator<pureRender> seqRender;
    CRegistrator<pureAppActivate> seqAppActivate;
    CRegistrator<pureAppDeactivate> seqAppDeactivate;
    CRegistrator<pureAppStart> seqAppStart;
    CRegistrator<pureAppEnd> seqAppEnd;
    CRegistrator<pureFrame> seqFrame;
    CRegistrator<pureScreenResolutionChanged> seqResolutionChanged;

    HWND m_hWnd;
    // CStats* Statistic;
};

class ENGINE_API CRenderDeviceBase : public IRenderDevice,
                                     public CRenderDeviceData
{
public:
};

// refs
class ENGINE_API CRenderDevice : public CRenderDeviceBase
{
public:
    class ENGINE_API CSecondVPParams //--#SM+#-- +SecondVP+
    {
        bool isActive; // Oeaa aeoeaaoee ?aiaa?a ai aoi?ie au?ii?o
        u8 frameDelay; // Ia eaeii eaa?a n iiiaioa i?ioeiai ?aiaa?a ai aoi?ie au?ii?o iu ia?i?i iiaue
                       //(ia ii?ao auou iaiuoa 2 - ea?aue aoi?ie eaa?, ?ai aieuoa oai aieaa ieceee FPS ai aoi?ii au?ii?oa)

    public:
        bool isCamReady;    // Oeaa aioiaiinoe eaia?u (FOV, iiceoey, e o.i) e ?aiaa?o aoi?iai au?ii?oa
        bool isFrameHidden; // The last rendered frame was a scope frame and was not presented

        IC bool IsSVPActive()
        {
            return isActive;
        }
        void SetSVPActive(bool bState);
        bool IsSVPFrame();

        IC u8 GetSVPFrameDelay()
        {
            return frameDelay;
        }
        void SetSVPFrameDelay(u8 iDelay)
        {
            frameDelay = iDelay;
            clamp<u8>(frameDelay, 2, u8(-1));
        }
    };

private:
    // Main objects used for creating and rendering the 3D scene
    u32 m_dwWindowStyle;
    RECT m_rcWindowBounds;
    RECT m_rcWindowClient;

    //u32 Timer_MM_Delta;
    //CTimer_paused Timer;
    //CTimer_paused TimerGlobal;
    CTimer TimerMM;

    void _Create(LPCSTR shName);
    void _Destroy(BOOL bKeepTextures);
    void _SetupStates();

public:
    // HWND m_hWnd;
    LRESULT MsgProc(HWND, UINT, WPARAM, LPARAM);

    // u32 dwFrame;
    // u32 dwPrecacheFrame;
    u32 dwPrecacheTotal;

    // u32 dwWidth, dwHeight;
    float fWidth_2, fHeight_2;
    // BOOL b_is_Ready;
    // BOOL b_is_Active;
    void OnWM_Activate(WPARAM wParam, LPARAM lParam);
    // An -unattended run starts as if the user had alt-tabbed out of it: it runs, but doesn't take the
    // focus, the input or the mouse cursor until the user switches to its window. True while another
    // window is in the foreground. Exclusive fullscreen needs the foreground, so it is never "background".
    bool unattended_background() const;
    // Whether the game may confine and move the cursor. In an -unattended run only while its window is
    // the foreground window, in every screen mode: Windows can refuse exclusive fullscreen the foreground,
    // and a cursor confined from the background would stay confined after the process ends.
    bool cursor_is_ours() const;
    // Each frame of an -unattended run and at the end of Reset: the cursor and the input follow the
    // foreground window, also where no WM_ACTIVATE says so, and a game that exclusive fullscreen has stopped
    // goes on after leaving it.
    void update_unattended_focus();
    // DX10 and DX11 can't become exclusive fullscreen while another window is in the foreground. Between
    // two frames: tries again, once, each time the user switches to the game.
    void retry_unattended_fullscreen();
    void take_cursor_and_input(BOOL take);

public:
    //ref_shader m_WireShader;
    //ref_shader m_SelectionShader;

    IRenderDeviceRender* m_pRender;

    BOOL m_bNearer;

    void SetNearer(BOOL enabled)
    {
        if (enabled && !m_bNearer)
        {
            m_bNearer = TRUE;
            mProject._43 -= EPS_L;
        }
        else if (!enabled && m_bNearer)
        {
            m_bNearer = FALSE;
            mProject._43 += EPS_L;
        }
        m_pRender->SetCacheXform(mView, mProject);
        //R_ASSERT(0);
        // TODO: re-implement set projection
        //RCache.set_xform_project (mProject);
    }

    void DumpResourcesMemoryUsage()
    {
        m_pRender->ResourcesDumpMemoryUsage();
    }

public:
    // Registrators
    //CRegistrator <pureRender > seqRender;
    // CRegistrator <pureAppActivate > seqAppActivate;
    // CRegistrator <pureAppDeactivate > seqAppDeactivate;
    // CRegistrator <pureAppStart > seqAppStart;
    // CRegistrator <pureAppEnd > seqAppEnd;
    //CRegistrator <pureFrame > seqFrame;
    CRegistrator<pureFrame> seqFrameMT;
    CRegistrator<pureDeviceReset> seqDeviceReset;
    xr_vector<xr_delegate<void()>> seqParallel;

    // ForserX: Pre-Render sequence
    xr_vector<xr_delegate<void()>> seqParallelRender;
    xr_vector<xr_delegate<void()>> seqParallelBeforRender;

    // seqParallelBeforRender is filled from the particle worker thread
    // (CParticleGroup::SItem::OnFrame) and drained on the main thread in
    // CRenderDevice::on_idle(). Guard every access with this section.
    // Same pattern as CEventAPI::CS and CEffect_Rain::rainCS.
    xrCriticalSection seqParallelBeforRenderCS;

    xr_delegate<void()> ParticleWorkerCallback;
    xr_delegate<void()> ModelDefferClear;

    xr_atomic_bool isRendering;

    // CPU stamps of one frame for the perf hub, written only while frame_record_on
    // Each field has one writer, and the hub reads them after the join
    struct FrameRecord
    {
        enum
        {
            task_pre_render,
            task_parallel_render,
            task_bones,
            task_game,
            task_count
        };

        u32 frame;
        u64 start;
        u64 cap[2];
        u64 present[2];
        u64 join[2];
        u64 task[task_count][2];
        // Ticks the render thread spun on GPU readbacks, none block in this renderer
        u64 wait;
        bool presented;
    };
    FrameRecord frame_record;
    bool frame_record_on;

    // LuaGC
    int LuaGCCount;
    bool LuaGCDone;
    xr_atomic_u64 LuaGCFrameStart{0};
    xr_atomic_u64 LuaGCRenderDuration{0};
    u64 LuaGCStepCost{0};
    xr_delegate<int()> LuaGC;
    xr_delegate<void()> LuaGCDebug;

    // Dependent classes
    //CResourceManager* Resources;

    CStats* Statistic;

    // Engine flow-control
    //float fTimeDelta;
    //float fTimeGlobal;
    //u32 dwTimeDelta;
    //u32 dwTimeGlobal;
    //u32 dwTimeContinual;

    // Cameras & projection
    //Fvector vCameraPosition;
    //Fvector vCameraDirection;
    //Fvector vCameraTop;
    //Fvector vCameraRight;

    //Fmatrix mView;
    //Fmatrix mProject;
    //Fmatrix mFullTransform;

    Fmatrix mInvView;
    Fmatrix mInvProject;
    Fmatrix mInvProjectHud;
    Fmatrix mInvFullTransform;

    CSecondVPParams m_SecondViewport; //--#SM+#-- +SecondVP+

    //float fFOV;
    //float fASPECT;

    CRenderDevice()
        : m_pRender(0)
#ifdef INGAME_EDITOR
          ,
          m_editor_module(0),
          m_editor_initialize(0),
          m_editor_finalize(0),
          m_editor(0),
          m_engine(0)
#endif // #ifdef INGAME_EDITOR
#ifdef PROFILE_CRITICAL_SECTIONS

#endif // #ifdef PROFILE_CRITICAL_SECTIONS
    {
        m_hWnd = NULL;
        b_is_Active = FALSE;
        b_is_Ready = FALSE;
        b_hide_cursor = FALSE;
        b_app_deactivated = false;
        Timer.Start();
        m_bNearer = FALSE;
        frame_record_on = false;

        m_SecondViewport.SetSVPActive(false);
        m_SecondViewport.SetSVPFrameDelay(2);
        m_SecondViewport.isCamReady = false;
        m_SecondViewport.isFrameHidden = false;
    };

    void Pause(BOOL bOn, BOOL bTimer, BOOL bSound, LPCSTR reason);
    bool Paused();

    // Scene control
    void PreCache(u32 amount, bool b_draw_loadscreen, bool b_wait_user_input);
    BOOL Begin();
    void Clear();
    void End();
    void FrameMove();

    // World camera only. HUD, attached-camera and icon projections are separate.
    struct CameraFrame
    {
        u32 frame, width, height;
        float fov, aspect, viewport_near, far_plane;
        Fvector eye, direction, top, right;
        Fmatrix view, project, inv_view, transform, inv_transform;
        Fmatrix prev_view, prev_project, prev_transform;
    };

    // Staging never advances history. A late camera change uses separate
    // storage so outstanding visibility and recording tasks keep their view.
    const CameraFrame& StageCameraFrame();
    const CameraFrame& CurrentCameraFrame() const
    {
        return reuseStagedCamera ? stagedCamera : lateCamera;
    }
    bool IsCameraFrameCurrent(const CameraFrame& frame) const;

    void overdrawBegin();
    void overdrawEnd();

    //Console Screenshot
    void Screenshot();

    // Mode control
    void DumpFlags();
    IC CTimer_paused* GetTimerGlobal()
    {
        return &TimerGlobal;
    }
    u32 TimerAsync()
    {
        return TimerGlobal.GetElapsed_ms();
    }
    u32 TimerAsync_MMT()
    {
        return TimerMM.GetElapsed_ms() + Timer_MM_Delta;
    }

    // Creation & Destroying
    void ConnectToRender();
    void Create(void);
    void Run(void);
    void Destroy(void);
    void Reset(bool precache = true);

    bool ChangeOutputMonitor(HMONITOR hTargetMon);

    // The main thread created the render window
    bool IsMainThread() const
    {
        return GetWindowThreadProcessId(m_hWnd, nullptr) == GetCurrentThreadId();
    }

    void Initialize(void);
    void ShutDown(void);

public:
    void time_factor(const float& time_factor)
    {
        Timer.time_factor(time_factor);
        TimerGlobal.time_factor(time_factor);
    }

    IC const float& time_factor() const
    {
        VERIFY(Timer.time_factor() == TimerGlobal.time_factor());
        return (Timer.time_factor());
    }

    Fvector& hud_to_world(Fvector& v, const Fmatrix& p)
    {
        mView.transform_tiny(v);
        p.transform_tiny(v);

        v.z -= ViewportNear;

        mInvProject.transform_tiny(v);
        mInvView.transform_tiny(v);

        return v;
    }

    Fvector& hud_to_world(Fvector& v)
    {
        return hud_to_world(v, mProjectHud);
    }

    Fvector& hud_to_world_dir(Fvector& v, const Fmatrix& p)
    {
        mView.transform_dir(v);
        p.transform_dir(v);

        mInvProject.transform_dir(v);
        mInvView.transform_dir(v);

        return v;
    }

    Fvector& hud_to_world_dir(Fvector& v)
    {
        return hud_to_world_dir(v, mProjectHud);
    }

    Fmatrix& hud_to_world(Fmatrix& m, const Fmatrix& p)
    {
        hud_to_world(m.c, p);
        hud_to_world_dir(m.i, p).normalize();
        hud_to_world_dir(m.j, p).normalize();
        hud_to_world_dir(m.k, p).normalize();
        return m;
    }

    Fmatrix& hud_to_world(Fmatrix& m)
    {
        return hud_to_world(m, mProjectHud);
    }

    Fmatrix& cam_to_world(Fmatrix& m)
    {
        return hud_to_world(m, mProjectCamAttached);
    }
    Fvector& world_to_hud(Fvector& v, const Fmatrix& p)
    {
        mInvView.transform_tiny(v);
        mInvProject.transform_tiny(v);

        v.z += ViewportNear;

        p.transform_tiny(v);
        mView.transform_tiny(v);
        return v;
    }

    Fvector& world_to_hud(Fvector& v)
    {
        return world_to_hud(v, mProjectHud);
    }

    Fvector& world_to_hud_dir(Fvector& v, const Fmatrix& p)
    {
        mInvView.transform_dir(v);
        mInvProject.transform_dir(v);

        p.transform_dir(v);
        mView.transform_dir(v);

        return v;
    }

    Fvector& world_to_hud_dir(Fvector& v)
    {
        return world_to_hud_dir(v, mProjectHud);
    }

    Fmatrix& world_to_hud(Fmatrix& m, const Fmatrix& p)
    {
        world_to_hud(m.c, p);
        world_to_hud_dir(m.i, p).normalize();
        world_to_hud_dir(m.j, p).normalize();
        world_to_hud_dir(m.k, p).normalize();
        return m;
    }

    Fmatrix& world_to_hud(Fmatrix& m)
    {
        return world_to_hud(m, mProjectHud);
    }

    // Multi-threading
    xr_task_group secondary_tasks;
    xr_task_group calculate_bones_tasks;

    ICF void remove_from_seq_parallel(const xr_delegate<void()>& delegate)
    {
        xr_vector<xr_delegate<void()>>::iterator I = std::find(
            seqParallel.begin(),
            seqParallel.end(),
            delegate);
        if (I != seqParallel.end())
            seqParallel.erase(I);
    }

    //AVO: elapsed famed counter (by alpet)
    IC u32 frame_elapsed()
    {
        return frame_timer.GetElapsed_ms();
    }

    // demonized: Perceivable distance depending on FOV, so that objects will behave normal in binoculars
    IC float GetPerceivedDist(const Fvector& p, float* real_dist = nullptr)
    {
        float dist = vCameraPosition.distance_to(p);
        float fov_rad = deg2rad(fFOV);
        float perceived_dist = dist * tanf(fov_rad * 0.5f);
        if (real_dist)
            *real_dist = dist;
        return perceived_dist;
    }

    IC float CalcSSADynamic(const Fvector& C, float R)
    {
        Fvector4 v_res1, v_res2;
        mFullTransform.transform(v_res1, C);
        mFullTransform.transform(v_res2, Fvector(C).mad(vCameraRight, R));
        return v_res1.sub(v_res2).magnitude();
    }

    IC void Device_CalcUpscaling()
    {
        extern u32 ps_r_upscaler_qual_token;
        extern int ps_ssfx_upscaler;

#if RENDER == R_R4
        extern u32 ps_r3_msaa;
        if (ps_r3_msaa > 0)
        {
            Msg("! UPSCALING ERROR : MSAA is enabled.");
            ps_ssfx_upscaler = 0;
        }
#else
        return;
#endif

        /*
            1.0f,	// DLAA/NativeAA
            0.77f,	// Ultra Quality
            0.666f, // Quality
            0.58f,	// Balanced
            0.5f,	// Performance
            0.33f	// Ultra Performance
        */

        if (ps_ssfx_upscaler == 0)
        {
            Real_Width = Target_Width;
            Real_Height = Target_Height;

            Msg("- UPSCALING : Resolution [ %ix%i ] -> [ %ix%i ]", Target_Width, Target_Height, Real_Width, Real_Height);
        }
        else
        {
            float render_scale = 1.0f;

            switch (ps_r_upscaler_qual_token)
            {
                //case 1:
                //render_scale = 0.77f;
                //break;
            case 2: // Quality
                render_scale = 0.666f;
                break;
            case 3: // Balanced
                render_scale = 0.58f;
                break;
            case 4: // Performance
                render_scale = 0.5f;
                break;
            case 5: // Ultra Performance
                render_scale = 0.33f;
                break;
            default: // DLAA/NativeAA
                render_scale = 1.0f;
            }

            Real_Width = Target_Width * render_scale;
            Real_Height = Target_Height * render_scale;

            Current_RenderScale = render_scale;

            Msg("- UPSCALING : Resolution [ %ix%i ] -> [ %ix%i ]", Target_Width, Target_Height, Real_Width, Real_Height);
        }
    }

public:
    void SetStreamlineMarker(sl::PCLMarker marker);
    void xr_stdcall on_idle();
    bool xr_stdcall on_message(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam, LRESULT& result);

private:
    void message_loop();
    virtual void _BCL AddSeqFrame(pureFrame* f, bool mt);
    virtual void _BCL RemoveSeqFrame(pureFrame* f);
    virtual CStatsPhysics* _BCL StatPhysics()
    {
        return Statistic;
    }

private:
    xr_imgui::ide m_imgui;

public:
    xr_imgui::ide& imgui()
    {
        return m_imgui;
    }
    bool imgui_shown() const
    {
        return m_imgui.is_shown();
    }
#ifdef INGAME_EDITOR
public:
    IC editor::ide* editor() const
    {
        return m_editor;
    }

private:
    void initialize_editor();
    void message_loop_editor();

private:
    typedef editor::initialize_function_ptr initialize_function_ptr;
    typedef editor::finalize_function_ptr finalize_function_ptr;

private:
    HMODULE m_editor_module;
    initialize_function_ptr m_editor_initialize;
    finalize_function_ptr m_editor_finalize;
    editor::ide* m_editor;
    engine_impl* m_engine;
#endif // #ifdef INGAME_EDITOR

private:
    CameraFrame stagedCamera, lateCamera;
    bool cameraStaged = false;
    bool reuseStagedCamera = false;
    void CaptureCameraFrame(CameraFrame& camera) const;
    bool CameraInputsMatch(const CameraFrame& camera) const;
    void CommitCameraFrame();
};

extern ENGINE_API CRenderDevice Device;
extern ENGINE_API CRenderDevice* DevicePtr;

#ifndef _EDITOR
#define RDEVICE Device
#else
#define RDEVICE EDevice
#endif

#ifdef ECO_RENDER
extern ENGINE_API float refresh_rate;
#endif // ECO_RENDER

extern ENGINE_API bool g_bBenchmark;

typedef xr_delegate<bool()> LOADING_EVENT;
extern ENGINE_API xr_list<LOADING_EVENT> g_loading_events;

class ENGINE_API CLoadScreenRenderer : public pureRender
{
public:
    CLoadScreenRenderer();
    void start(bool b_user_input);
    void stop();
    virtual void OnRender();

    bool b_registered;
    bool b_need_user_input;

    bool IsActive() const
    {
        return b_registered;
    }
};

extern ENGINE_API CLoadScreenRenderer load_screen_renderer;
